"""Run: python -m unittest discover -s scripts -p 'test_verify_postgres_logical_backup.py' -v

Opt-in real drill: OLY_N4_INTEGRATION_DSN=<dedicated loopback URL>
OLY_N4_PG_BIN=<absolute client directory>. Creates/retains only UUID databases;
never seeds the supplied source. Integration evidence is printed as JSON.
"""
import copy
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import subprocess
import unittest
from unittest import mock

spec = importlib.util.spec_from_file_location('n4_backup', Path(__file__).with_name('verify_postgres_logical_backup.py'))
b = importlib.util.module_from_spec(spec)
spec.loader.exec_module(b)

EXPECTED_MIGRATIONS = [
    [1, '0001_cell_kernel_v1'],
    [2, '0002_task_runner_dispatch_guard'],
    [3, '0003_dispatch_authorization'],
    [4, '0004_task_recovery_scan'],
    [5, '0005_authority_provision'],
    [6, '0006_task_result_journal'],
    [7, '0007_task_install_candidates'],
    [8, '0008_task_candidate_prevention'],
    [9, '0009_task_candidate_successor_proposals'],
    [10, '0010_task_candidate_successor_installation'],
    [11, '0011_task_successor_recovery_index'],
    [12, '0012_admission_quota'],
    [13, '0013_synchronous_genesis'],
    [14, '0014_admission_bytes'],
    [15, '0015_admission_account_lifecycle'],
    [16, '0016_command_deadline_expiry'],
    [17, '0017_world_roles'],
    [18, '0018_scenes'],
    [19, '0019_memory_scopes'],
    [20, '0020_budget'],
    [21, '0021_timeline'],
    [22, '0022_budget_transfer'],
    [23, '0023_director'],
    [24, '0024_entitlement'],
    [25, '0025_entitlement_roles'],
    [26, '0026_director_runtime'],
    [27, '0027_director_consumption'],
    [28, '0028_director_memory'],
    [29, '0029_director_batches'],
    [30, '0030_budget_reservation_expiry'],
    [31, '0031_scene_message_governance'],
    [32, '0032_timeline_retention'],
    [33, '0033_memory_forget'],
    [34, '0034_legacy_backlog_drain'],
    [35, '0035_partition_share_lock'],
    [36, '0036_director_autonomy'],
    [37, '0037_director_autonomy_default_pause'],
    [38, '0038_memory_shares'],
    [39, '0039_memory_embeddings'],
    [40, '0040_memory_contexts'],
]


class SafetyTests(unittest.TestCase):
    def test_explicit_dedicated_loopback_only(self):
        for url, name in [
            ('postgresql://postgres@127.0.0.1:55432/oly_continuous_test', 'oly_continuous_test'),
            ('postgresql://u:p%40ss@[::1]:55432/isolated_test', 'isolated_test')]:
            self.assertEqual(b.connection(url, name)['PGDATABASE'], name)
        for url in [
            'postgresql://u@localhost:55432/oly_test',
            'postgresql://u@192.168.1.2:55432/oly_test',
            'postgresql://u@127.0.0.1/oly_test',
            'postgresql://u@127.0.0.1:55432/production',
            'postgresql://u@127.0.0.1:55432/oly_test?host=remote',
            'postgresql://u@127.0.0.1:55432/oly_test?service=prod',
            'postgresql://u@127.0.0.1:55432/oly_test#fragment',
            'postgresql://u@127.0.0.1:55432/oly_test/extra',
            'postgresql://u@127.0.0.1:55432/other_test',
            'postgresql://u:secret%0Avalue@127.0.0.1:55432/oly_test']:
            with self.subTest(url=url), self.assertRaises(b.DrillError):
                b.connection(url, 'oly_test')

    def test_environment_removes_libpq_overrides_and_dsn(self):
        with mock.patch.dict(os.environ, {'PGSERVICE': 'production', 'PGHOSTADDR': 'remote',
                'PGOPTIONS': 'danger', 'SECRET_DSN': 'postgresql://u:secret@127.0.0.1:1/a_test'}):
            env = b.environment(b.connection('postgresql://u:p@127.0.0.1:55432/a_test', 'a_test'))
        self.assertNotIn('PGSERVICE', env)
        self.assertNotIn('PGHOSTADDR', env)
        self.assertNotIn('SECRET_DSN', env)
        self.assertEqual(env['PGPASSWORD'], 'p')
        self.assertEqual(env['PGPASSFILE'], os.devnull)

    def test_external_errors_never_echo_credentials(self):
        tools = object.__new__(b.Tools)
        tools.paths = {'psql': '/explicit/psql'}
        for failure in [subprocess.CompletedProcess([], 1, '', 'postgresql://u:password@host/db password=secret'),
                        subprocess.TimeoutExpired(['postgresql://u:secret@host/db'], 1)]:
            with mock.patch.object(subprocess, 'run') as run:
                if isinstance(failure, Exception):
                    run.side_effect = failure
                else:
                    run.return_value = failure
                with self.assertRaises(b.DrillError) as raised:
                    tools.sql({}, 'SELECT 1')
                self.assertNotIn('password', str(raised.exception))
                self.assertNotIn('secret', str(raised.exception))

    def test_full_keys_and_all_columns_affect_digest(self):
        rows = [{'tenant': '0101', 'stream': 'aa', 'seq': 1, 'payload': '\\x00ff'},
                {'tenant': '0102', 'stream': 'aa', 'seq': 1, 'payload': '\\x00ff'}]
        base = b.digest_rows(rows)
        for changed in [[rows[0]], [rows[0], rows[0]],
                        [dict(rows[0], payload='\\x00fe'), rows[1]],
                        [dict(rows[0], seq=2), rows[1]]]:
            self.assertNotEqual(base, b.digest_rows(changed))
        self.assertEqual(base, b.digest_rows([dict(reversed(list(r.items()))) for r in rows]))

    def test_mismatch_fails_closed(self):
        base = dict(tables={'acl': {'rows': 2, 'key': ['tenant', 'stream', 'principal'], 'sha256': 'a'}},
                    sequences={'public.seq': [104, True]}, migrations=[[1, '0001']], schema_sha256='abc')
        for field in base:
            changed = copy.deepcopy(base)
            changed[field] = None
            with self.subTest(field=field), self.assertRaisesRegex(b.DrillError, field):
                b.compare(base, changed)

    def test_repository_migration_chain(self):
        schema = Path(__file__).resolve().parent.parent / 'schema'
        self.assertEqual([[int(path.name[:4]), path.stem] for path in sorted(schema.glob('*.sql'))],
                         EXPECTED_MIGRATIONS)

    def test_manifest_rejects_missing_admission_table_migration_or_invalid_occupancy(self):
        reader = mock.Mock()
        tables = [json.dumps(['oly_cell', name, ['id']]) for name in sorted(b.REQUIRED)]
        migrations = EXPECTED_MIGRATIONS
        reader.query.return_value = [row for row in tables if 'admission_accounts' not in row]
        with self.assertRaisesRegex(b.DrillError, 'required OLY'):
            b.manifest(reader, migrations)
        for missing in migrations:
            reader.query.side_effect = [tables, [json.dumps(row) for row in migrations if row != missing]]
            with self.subTest(missing=missing), self.assertRaisesRegex(b.DrillError, 'migration'):
                b.manifest(reader, migrations)
        reader.query.side_effect = [tables, list(map(json.dumps, migrations[:-1] + [migrations[-1][:1] + ['tampered']]))]
        with self.assertRaisesRegex(b.DrillError, 'migration'):
            b.manifest(reader, migrations)

        def query(sql):
            if 'pg_index' in sql:
                return tables
            if 'FROM oly_cell.schema_migrations' in sql:
                return list(map(json.dumps, migrations))
            return ['1'] if failure in sql else []

        reader.query.side_effect = query
        for failure, message in [('FROM oly_cell.admission_accounts', 'admission account occupancy'),
                                 ('octet_length(i.canonical_input)', 'admission receipt bytes')]:
            with self.subTest(failure=failure), self.assertRaisesRegex(b.DrillError, message):
                b.manifest(reader, migrations)

    def test_create_collision_never_reuses_or_drops_database(self):
        tools = mock.Mock()
        tools.sql.side_effect = b.DrillError('collision')
        conn = b.connection('postgresql://u@127.0.0.1:55432/a_test', 'a_test')
        with self.assertRaises(b.DrillError):
            b.create_database(tools, conn, 'oly_n4_restore_')
        query = tools.sql.call_args.args[1]
        self.assertRegex(query, r'^CREATE DATABASE "oly_n4_restore_[a-f0-9]{32}" TEMPLATE template0;$')
        self.assertNotIn('DROP', query)
        self.assertEqual(tools.sql.call_count, 1)


def fixture_rows(tools, env, table, keys):
    """Read complete rows in full-PK order; identifiers come from fixture constants."""
    order = ','.join(b.ident(key) for key in keys)
    return json.loads(tools.sql(env, f"""
        SELECT coalesce(json_agg(row_to_json(r)), '[]'::json)
        FROM (SELECT * FROM oly_cell.{b.ident(table)} ORDER BY {order}) r;
    """))


def constraint_probe(tools, env, sql):
    """Exercise restored triggers and deferred proofs without retaining any writes.

    A multi-statement probe may explicitly SET CONSTRAINTS ALL IMMEDIATE before
    changing a dependency. The final check also catches initially deferred proofs.
    Return SQLSTATE with the CHECK identity or error message. Successful probes
    report the affected row count so a no-op cannot pass as a valid insert.
    """
    return json.loads(tools.sql(env, f"""
        BEGIN;
        CREATE FUNCTION pg_temp.n4_constraint_probe() RETURNS json
        LANGUAGE plpgsql AS $$
        DECLARE affected bigint; failed_schema text; failed_table text; failed_check text;
        BEGIN
            EXECUTE {b.literal(sql)};
            GET DIAGNOSTICS affected = ROW_COUNT;
            SET CONSTRAINTS ALL IMMEDIATE;
            RETURN json_build_array('no_error',affected);
        EXCEPTION WHEN check_violation THEN
            GET STACKED DIAGNOSTICS failed_schema = SCHEMA_NAME, failed_table = TABLE_NAME,
                                    failed_check = CONSTRAINT_NAME;
            RETURN json_build_array(SQLSTATE,failed_schema,failed_table,failed_check);
        WHEN OTHERS THEN
            RETURN json_build_array(SQLSTATE,SQLERRM);
        END $$;
        SELECT pg_temp.n4_constraint_probe();
        ROLLBACK;
    """))


# Tenants share stream/principal/command/task IDs: truncated identity comparison
# cannot prove this fixture. All source writes below target our newly created UUID DB.
SEED_TENANTS = r"""
BEGIN;
DO $$
DECLARE t oly_cell.id16; s oly_cell.id16 := decode(repeat('22',16),'hex');
 p oly_cell.id16 := decode(repeat('33',16),'hex');
 c oly_cell.id16 := decode(repeat('44',16),'hex');
 pending oly_cell.id16 := decode(repeat('45',16),'hex');
 ticket oly_cell.id16 := decode(repeat('55',16),'hex');
 task oly_cell.id16 := decode(repeat('66',16),'hex');
 candidate oly_cell.id16 := decode(repeat('aa',16),'hex');
 candidate_bytes bytea; proposal_bytes bytea;
 part integer; now_ms bigint; i integer;
BEGIN
FOREACH i IN ARRAY ARRAY[{tenants}] LOOP
 t := decode(repeat('11',15)||lpad(to_hex(i),2,'0'),'hex');
 part := oly_cell.partition_v1(t,s); now_ms := oly_cell.wall_ms();
 -- No ON CONFLICT: each scenario must own an independent partition.
 INSERT INTO oly_cell.partitions(partition_id,cell_id,owner_epoch,phase)
 VALUES(part,t,1,'active');
 INSERT INTO oly_cell.identity_issuers VALUES(t,1,'external-keyring-reference',0,now_ms+1000000,2000000,true);
 INSERT INTO oly_cell.stream_heads(tenant_id,stream_id,partition_id) VALUES(t,s,part);
 -- Migration 0012 meters new receipts and releases the slot on first terminal transition.
 INSERT INTO oly_cell.admission_accounts(tenant_id,partition_id,principal_id,max_pending)
 VALUES(t,part,p,10);
 INSERT INTO oly_cell.receipts(tenant_id,principal_id,stream_id,action,command_id,partition_id,
 identity_version,issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,
 digest_version,request_digest,state,accepted_at_ms,terminal_at_ms,retain_until_ms,
 result_head_seq,result_state_revision,result_policy_revision,result_acl_revision,required_permissions)
 VALUES(t,p,s,'append',c,part,1,1,now_ms-1,now_ms+1000000,decode(repeat('77',32),'hex'),
 1,decode(repeat('88',32),'hex'),'committed',now_ms,now_ms+1000,now_ms+2000000,1,1,0,1,1);
 INSERT INTO oly_cell.facts VALUES(t,s,1,c,p,'append',c,1,'message',NULL,
 decode('000aff80','hex'),now_ms);
 UPDATE oly_cell.stream_heads SET head_seq=1,state_revision=1,acl_revision=1,
 current_state=decode('00ff80','hex') WHERE tenant_id=t AND stream_id=s;
 INSERT INTO oly_cell.acl VALUES(t,s,p,7,1);
 INSERT INTO oly_cell.receipts(tenant_id,principal_id,stream_id,action,command_id,partition_id,
 identity_version,issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,
 digest_version,request_digest,state,accepted_at_ms,required_permissions)
 VALUES(t,p,s,'append',pending,part,1,1,now_ms-1,now_ms+1000000,decode(repeat('77',32),'hex'),
 1,decode(repeat('88',32),'hex'),'accepted',now_ms,1);
 INSERT INTO oly_cell.inbox(tenant_id,principal_id,stream_id,action,command_id,ready_at_ms,input_schema,canonical_input)
 VALUES(t,p,s,'append',pending,now_ms,1,decode('000aff','hex'));
 INSERT INTO oly_cell.quota_accounts VALUES(t,part,p,'credits',1000,0,0);
 INSERT INTO oly_cell.charge_reservations(tenant_id,ticket_id,partition_id,principal_id,unit,
 origin_principal_id,stream_id,origin_action,origin_command_id,reserved_amount)
 VALUES(t,ticket,part,p,'credits',p,s,'append',CASE WHEN i>=3 THEN pending ELSE c END,10);
 UPDATE oly_cell.charge_reservations SET state='settled',actual_amount=4,settled_at_ms=now_ms
 WHERE tenant_id=t AND ticket_id= ticket;
 INSERT INTO oly_cell.tasks(tenant_id,task_id,stream_id,partition_id,origin_principal_id,
 origin_action,origin_command_id,ready_at_ms,ticket_id,input)
 -- The prevented task must retain a nonterminal origin; c is already committed.
 VALUES(t,task,s,part,p,'append',CASE WHEN i>=3 THEN pending ELSE c END,
        now_ms,ticket,decode('00ff','hex'));
 UPDATE oly_cell.tasks SET state='claimed',generation=2,attempt=1,claim_until_ms=now_ms+1000
 WHERE tenant_id=t AND task_id=task;
 INSERT INTO oly_cell.task_attempts(tenant_id,task_id,attempt,generation,state,supplier,effect_key,
 supplier_supports_idempotency,dispatch_intent_at_ms,external_request_state)
 VALUES(t,task,1,2,'dispatching','fixture','effect',true,now_ms,'intent');
 UPDATE oly_cell.tasks SET state='dispatching' WHERE tenant_id=t AND task_id=task;
 INSERT INTO oly_cell.outbox(tenant_id,outbox_id,stream_id,partition_id,origin_principal_id,
 origin_action,origin_command_id,task_id,effect_key,payload)
 VALUES(t,c,s,part,p,'append',c,task,'outbound',decode('00ff80','hex'));
 -- Migration 0006: two retained results, one installed result under full keys.
 INSERT INTO oly_cell.task_result_journal
 (tenant_id,task_id,stream_id,partition_id,generation,attempt,retained_epoch,
  codec_version,payload,payload_digest)
 VALUES(t,task,s,part,2,1,1,1,decode('000aff80','hex'),
        sha256(decode('000aff80','hex')));
 -- Migration 0007: opaque SQL bytea fixtures exercise logical restoration only.
 -- These are not OLYB batches and make no adapter codec validity claim.
 -- Reuse candidate/task IDs across tenants; bytes and SHA256 differ per tenant.
 candidate_bytes := decode('00ff80'||lpad(to_hex(i),2,'0'),'hex');
 INSERT INTO oly_cell.task_install_candidates
 (tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,
  candidate_id,batch_digest,batch_bytes,created_epoch,created_at_ms)
 VALUES(t,task,s,part,2,1,sha256(decode('000aff80','hex')),
        candidate,sha256(candidate_bytes),candidate_bytes,1,now_ms);
 IF i=2 THEN
  UPDATE oly_cell.task_attempts SET state='result',result=''::bytea
  WHERE tenant_id=t AND task_id=task;
  UPDATE oly_cell.tasks SET state='result',result=''::bytea
  WHERE tenant_id=t AND task_id=task;
  UPDATE oly_cell.tasks SET state='terminal' WHERE tenant_id=t AND task_id=task;
  -- Terminal receipt c has the same empty result as the terminal task. Write
  -- candidate then journal links in this transaction; deferred proof runs at COMMIT.
  -- Leave confirmed_at_ms NULL to retain installed-but-unconfirmed recovery evidence.
  UPDATE oly_cell.task_install_candidates SET installed_at_ms=now_ms,
   installed_principal_id=p,installed_action='append',installed_command_id=c,
   installed_request_digest=decode(repeat('88',32),'hex')
  WHERE tenant_id=t AND task_id=task AND generation=2 AND attempt=1;
  UPDATE oly_cell.task_result_journal SET installed_at_ms=now_ms,
   installed_principal_id=p,installed_action='append',installed_command_id=c,
   installed_request_digest=decode(repeat('88',32),'hex')
  WHERE tenant_id=t AND task_id=task AND generation=2 AND attempt=1;
 ELSIF i>=3 THEN
  -- Migration 0008 validates current owner/ACL/lifecycle and the accepted origin.
  -- The journal remains outstanding; prevention never installs or confirms it.
  UPDATE oly_cell.task_install_candidates
   SET prevented_at_ms=oly_cell.wall_ms(),prevention_epoch=1
  WHERE tenant_id=t AND task_id=task AND generation=2 AND attempt=1;
  -- Migration 0009 retains one immutable successor proposal for this prevented
  -- root/result key. Opaque SQL bytes are evidence, not an OLYB/installable batch.
  proposal_bytes := decode('00fe81'||lpad(to_hex(i),2,'0'),'hex');
  INSERT INTO oly_cell.task_candidate_successor_proposals
  (tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,
   predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,batch_bytes,
   created_epoch,created_at_ms)
  VALUES(t,task,s,part,2,1,sha256(decode('000aff80','hex')),
         candidate,sha256(candidate_bytes),decode(repeat('bb',16),'hex'),
         sha256(proposal_bytes),proposal_bytes,1,0);
  -- The guard supplies created_at_ms; tenant 3 stays proposal-only.
  IF i>=4 THEN
   INSERT INTO oly_cell.task_candidate_successor_activations
   (tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,
    predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,
    activation_epoch,activated_at_ms)
   SELECT tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,
          predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,1,0
   FROM oly_cell.task_candidate_successor_proposals
   WHERE tenant_id=t AND task_id=task AND generation=2 AND attempt=1;
   IF i>=5 THEN
    -- Schema10 prebinds the exact accepted origin BEFORE terminal business writes.
    -- Guard supplies installed_at_ms; root and proposal are never updated here.
    UPDATE oly_cell.task_candidate_successor_activations SET
     installed_epoch=1,installed_at_ms=0,installed_principal_id=p,
     installed_action='append',installed_command_id=pending,
     installed_request_digest=decode(repeat('88',32),'hex')
    WHERE tenant_id=t AND task_id=task AND generation=2 AND attempt=1;
    UPDATE oly_cell.receipts SET state='committed',terminal_at_ms=oly_cell.wall_ms(),
     retain_until_ms=now_ms+2000000,result_head_seq=1,result_state_revision=1,
     result_policy_revision=0,result_acl_revision=1,result=decode('00ab80','hex')
    WHERE tenant_id=t AND principal_id=p AND stream_id=s
      AND action='append' AND command_id=pending;
    UPDATE oly_cell.inbox SET state='committed'
    WHERE tenant_id=t AND principal_id=p AND stream_id=s
      AND action='append' AND command_id=pending;
    UPDATE oly_cell.task_attempts SET state='result',result=decode('00ab80','hex')
    WHERE tenant_id=t AND task_id=task;
    UPDATE oly_cell.tasks SET state='result',result=decode('00ab80','hex')
    WHERE tenant_id=t AND task_id=task;
    UPDATE oly_cell.tasks SET state='terminal' WHERE tenant_id=t AND task_id=task;
    -- Journal last: its BEFORE proof requires the now-terminal receipt/task.
    UPDATE oly_cell.task_result_journal j SET
     installed_at_ms=a.installed_at_ms,installed_principal_id=a.installed_principal_id,
     installed_action=a.installed_action,installed_command_id=a.installed_command_id,
     installed_request_digest=a.installed_request_digest
    FROM oly_cell.task_candidate_successor_activations a
    WHERE (j.tenant_id,j.task_id,j.generation,j.attempt)=
          (a.tenant_id,a.task_id,a.generation,a.attempt)
      AND j.tenant_id=t AND j.task_id=task AND j.generation=2 AND j.attempt=1;
    IF i=6 THEN
     UPDATE oly_cell.task_candidate_successor_activations SET confirmed_at_ms=0
     WHERE tenant_id=t AND task_id=task AND generation=2 AND attempt=1;
    END IF;
   END IF;
  END IF;
 END IF;
END LOOP;
END $$;
COMMIT;
"""

SEED = SEED_TENANTS.format(tenants='1,3,4,5,6') + r"""
BEGIN;
-- Tenants 4 and 6 have the same five-byte charge, live and released.
UPDATE oly_cell.admission_accounts SET max_pending_bytes=5
 WHERE tenant_id IN (decode(repeat('11',15)||'04','hex'),decode(repeat('11',15)||'06','hex'));
CREATE SEQUENCE public.n4_sequence START 97 INCREMENT 7;
CREATE SEQUENCE public.n4_unused_sequence START 401;
CREATE TABLE public.n4_precision(id bigint PRIMARY KEY, amount numeric(50,20), data jsonb);
INSERT INTO public.n4_precision VALUES
 (9007199254740993,12345678901234567890.12345678901234567890,
 '{"precise":12345678901234567890.12345678901234567890,"null":null}');
SELECT nextval('public.n4_sequence');
SELECT nextval('public.n4_sequence');
COMMIT;
"""


@unittest.skipUnless(os.environ.get('OLY_N4_INTEGRATION_DSN'), 'explicit real drill opt-in required')
class RealDrillTests(unittest.TestCase):
    def check_admission_guards(self, tools, env):
        # Tenant 1 has one accepted command with no task dependencies. Use only
        # its pre-provisioned account and fresh command IDs for the boundary test.
        tenant = "decode(repeat('11',15)||'01','hex')"
        stream = "decode(repeat('22',16),'hex')"
        account = (f"tenant_id={tenant} AND partition_id=oly_cell.partition_v1({tenant},{stream}) "
                   "AND principal_id=decode(repeat('33',16),'hex')")
        command = (f"tenant_id={tenant} AND stream_id={stream} AND action='append' "
                   "AND principal_id=decode(repeat('33',16),'hex') AND command_id=decode(repeat('45',16),'hex')")
        fill = f"""WITH admitted AS (
            INSERT INTO oly_cell.receipts(tenant_id,principal_id,stream_id,action,command_id,partition_id,
                identity_version,issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,
                digest_version,request_digest,state,accepted_at_ms,required_permissions)
            SELECT tenant_id,principal_id,stream_id,action,decode(repeat('46',15)||lpad(to_hex(n),2,'0'),'hex'),
                   partition_id,identity_version,issuer_generation,issued_at_ms,admission_until_ms,
                   identity_authentication,digest_version,request_digest,'accepted',accepted_at_ms,required_permissions
            FROM oly_cell.receipts CROSS JOIN generate_series(1,{{count}}) AS g(n) WHERE {command}
            RETURNING tenant_id,principal_id,stream_id,action,command_id,accepted_at_ms)
            INSERT INTO oly_cell.inbox(tenant_id,principal_id,stream_id,action,command_id,ready_at_ms,
                                       input_schema,canonical_input)
            SELECT tenant_id,principal_id,stream_id,action,command_id,accepted_at_ms,1,decode('000aff','hex')
            FROM admitted;"""
        running = (f"UPDATE oly_cell.receipts SET state='running' WHERE {command};"
                   f"UPDATE oly_cell.inbox SET state='running',claim_until_ms=oly_cell.wall_ms()+1000 WHERE {command};")
        terminal = ("UPDATE oly_cell.receipts SET state='cancelled',terminal_at_ms=oly_cell.wall_ms(),"
                    f"retain_until_ms=oly_cell.wall_ms()+2000000 WHERE {command};"
                    f"UPDATE oly_cell.inbox SET state='cancelled',claim_until_ms=NULL WHERE {command};"
                    f"UPDATE oly_cell.receipts SET state='cancelled',audit_hold=true WHERE {command};")
        # A running command keeps its slot. Rewriting terminal metadata must not
        # release it twice. Each probe flushes deferred proofs and rolls back.
        for transition, state, pending in [('', 'running', 10), (terminal, 'cancelled', 9)]:
            check = f"""SELECT 1 FROM oly_cell.admission_accounts WHERE {account}
                AND pending={pending} AND max_pending=10 AND pending_bytes={pending * 3}
                AND max_pending_bytes IS NULL AND EXISTS (
                    SELECT 1 FROM oly_cell.receipts WHERE {command} AND state='{state}'
                      AND admission_metered AND admission_bytes=3);"""
            self.assertEqual(constraint_probe(tools, env, fill.format(count=9) + running + transition + check),
                             ['no_error', 1], state)
        retired = f'UPDATE oly_cell.admission_accounts SET retired=true WHERE {account};'
        retired_check = (f"SELECT 1 FROM oly_cell.admission_accounts WHERE {account} "
                         "AND retired AND pending=9 AND pending_bytes=27;")
        self.assertEqual(constraint_probe(tools, env, fill.format(count=9) + running + terminal +
                                          retired + retired_check), ['no_error', 1])
        self.assertEqual(constraint_probe(tools, env, retired + fill.format(count=1)),
                         ['P0001', 'cell.admission_quota_exhausted'])
        # Two task inputs add 2+2 bytes to a running command's 3-byte inbox.
        # After release, a new task must leave both the counter and marker alone.
        limit = f'UPDATE oly_cell.admission_accounts SET max_pending_bytes=7 WHERE {account};'
        add_task = f"""INSERT INTO oly_cell.tasks(tenant_id,task_id,stream_id,partition_id,
                origin_principal_id,origin_action,origin_command_id,ready_at_ms,input)
            SELECT tenant_id,decode(repeat('{{id}}',16),'hex'),stream_id,partition_id,
                   principal_id,action,command_id,accepted_at_ms,decode('00ff','hex')
            FROM oly_cell.receipts WHERE {command};"""
        at_limit = limit + running + add_task.format(id='68') + add_task.format(id='69')
        late_task = add_task.format(id='70')
        for transition, pending, size in [('', 1, 7), (terminal + late_task, 0, 0)]:
            check = f"""SELECT 1 FROM oly_cell.admission_accounts WHERE {account}
                AND pending={pending} AND pending_bytes={size} AND max_pending_bytes=7
                AND EXISTS (SELECT 1 FROM oly_cell.receipts WHERE {command} AND admission_bytes=7);"""
            self.assertEqual(constraint_probe(tools, env, at_limit + transition + check),
                             ['no_error', 1], (env['PGDATABASE'], size))
        for sql, message in [
                (fill.format(count=10), 'cell.admission_quota_exhausted'),
                (limit + fill.format(count=2), 'cell.admission_quota_exhausted'),
                (at_limit + late_task, 'cell.admission_quota_exhausted'),
                (f'UPDATE oly_cell.admission_accounts SET pending_bytes=4 WHERE {account};',
                 'cell.admission_counter_immutable'),
                (f'UPDATE oly_cell.receipts SET admission_bytes=NULL WHERE {command};',
                 'cell.admission_marker_immutable'),
                (f"UPDATE oly_cell.inbox SET canonical_input=decode('01','hex') WHERE {command};",
                 'cell.admission_input_immutable'),
                (f'UPDATE oly_cell.receipts SET admission_metered=false WHERE {command};',
                 'cell.admission_marker_immutable'),
                (f'UPDATE oly_cell.admission_accounts SET pending=pending+1 WHERE {account};',
                 'cell.admission_counter_immutable')]:
            with self.subTest(database=env['PGDATABASE'], admission_guard=message):
                self.assertEqual(constraint_probe(tools, env, sql), ['P0001', message])

    def check_synchronous_genesis(self, tools, env):
        # Reuse tenant 1's valid identity window with a fresh command. The issue
        # guard must replace 0 before genesis copies the database acceptance time.
        insert = """WITH inserted AS (
            INSERT INTO oly_cell.receipts(tenant_id,principal_id,stream_id,action,command_id,partition_id,
                identity_version,issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,
                digest_version,request_digest,state,result_code,accepted_at_ms,terminal_at_ms,
                retain_until_ms,required_permissions)
            SELECT tenant_id,principal_id,stream_id,'stream.create',decode(repeat('47',16),'hex'),partition_id,
                   identity_version,issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,
                   digest_version,request_digest,'{state}','{code}',0,{terminal},retain_until_ms,required_permissions
            FROM oly_cell.receipts WHERE tenant_id=decode(repeat('11',15)||'01','hex')
              AND principal_id=decode(repeat('33',16),'hex') AND stream_id=decode(repeat('22',16),'hex')
              AND action='append' AND command_id=decode(repeat('44',16),'hex')
            RETURNING accepted_at_ms,terminal_at_ms,admission_until_ms,admission_metered,admission_bytes)
            SELECT 1 FROM inserted WHERE accepted_at_ms>0 AND accepted_at_ms<admission_until_ms
              AND NOT admission_metered AND admission_bytes IS NULL AND terminal_at_ms={expected};"""
        # Admission always precedes admission_until_ms, so an explicit timestamp
        # equal to that boundary cannot be mistaken for an automatic stamp.
        for terminal, expected in [('NULL', 'accepted_at_ms'), ('admission_until_ms', 'admission_until_ms')]:
            sql = insert.format(state='committed', code='stream.created', terminal=terminal, expected=expected)
            self.assertEqual(constraint_probe(tools, env, sql), ['no_error', 1], (env['PGDATABASE'], terminal))

        # 0001 leaves the terminal-time CHECK unnamed. Identify it by column,
        # independently of generated names and localized PostgreSQL messages.
        checks = tools.sql(env, """SELECT c.conname FROM pg_constraint c
            JOIN pg_attribute a ON a.attrelid=c.conrelid AND a.attnum=ANY(c.conkey)
            WHERE c.conrelid='oly_cell.receipts'::regclass AND c.contype='c'
              AND c.convalidated AND a.attname='terminal_at_ms';""").splitlines()
        self.assertEqual(len(checks), 1, env['PGDATABASE'])
        for state, code in [('failed', 'stream.created'), ('committed', 'stream.updated')]:
            sql = insert.format(state=state, code=code, terminal='NULL', expected='accepted_at_ms')
            self.assertEqual(constraint_probe(tools, env, sql), ['23514', 'oly_cell', 'receipts', checks[0]],
                             (env['PGDATABASE'], state, code))

    def check_successor_restore_guards(self, tools, env):
        def key(i):
            return (f"tenant_id=decode(repeat('11',15)||'{i:02x}','hex') "
                    "AND task_id=decode(repeat('66',16),'hex') AND generation=2 AND attempt=1")

        def receipt_key(i):
            return (f"tenant_id=decode(repeat('11',15)||'{i:02x}','hex') "
                    "AND principal_id=decode(repeat('33',16),'hex') "
                    "AND stream_id=decode(repeat('22',16),'hex') AND action='append' "
                    "AND command_id=decode(repeat('45',16),'hex')")

        def reject(name, sql, message):
            with self.subTest(successor_restore_guard=name):
                self.assertEqual(constraint_probe(tools, env, sql), ['P0001', message])

        activation_table = 'oly_cell.task_candidate_successor_activations'
        proposal_table = 'oly_cell.task_candidate_successor_proposals'
        # Exercise each restored activation's immutable identity and evidence fields.
        for i in (4, 5, 6):
            for column, expression in {
                'tenant_id': "decode(repeat('12',16),'hex')",
                'task_id': "decode(repeat('67',16),'hex')",
                'stream_id': "decode(repeat('23',16),'hex')",
                'partition_id': '(partition_id+1)%65536',
                'generation': 'generation+1', 'attempt': 'attempt+1',
                'original_payload_digest': "sha256(decode('01','hex'))",
                'predecessor_id': "decode(repeat('cc',16),'hex')",
                'predecessor_batch_digest': "sha256(decode('02','hex'))",
                'candidate_id': "decode(repeat('dd',16),'hex')",
                'batch_digest': "sha256(decode('03','hex'))",
                'activation_epoch': 'activation_epoch+1', 'activated_at_ms': 'activated_at_ms+1',
            }.items():
                reject(f'immutable_activation_{i}_{column}',
                       f'UPDATE {activation_table} SET {column}={expression} WHERE {key(i)};',
                       'cell.successor_activation_conflict')
            reject(f'delete_activation_{i}', f'DELETE FROM {activation_table} WHERE {key(i)};',
                   'cell.successor_activation_conflict')
            reject(f'immutable_proposal_{i}',
                   f'UPDATE {proposal_table} SET created_at_ms=created_at_ms+1 WHERE {key(i)};',
                   'cell.successor_proposal_immutable')
            reject(f'delete_proposal_{i}', f'DELETE FROM {proposal_table} WHERE {key(i)};',
                   'cell.successor_proposal_immutable')
            if i>=5:
                for assignments in (
                        'installed_epoch=installed_epoch+1', 'installed_at_ms=installed_at_ms+1',
                        "installed_principal_id=decode(repeat('34',16),'hex')",
                        "installed_action='other'", "installed_command_id=decode(repeat('44',16),'hex')",
                        "installed_request_digest=decode(repeat('89',32),'hex')",
                        'installed_epoch=NULL,installed_at_ms=NULL,installed_principal_id=NULL,'
                        'installed_action=NULL,installed_command_id=NULL,installed_request_digest=NULL'):
                    reject(f'immutable_installedlink_{i}_{assignments}',
                           f'UPDATE {activation_table} SET {assignments} WHERE {key(i)};',
                           'cell.successor_activation_conflict')
            if i==6:
                for value in ('NULL', 'confirmed_at_ms+1'):
                    reject(f'immutable_confirmation_{value}',
                           f'UPDATE {activation_table} SET confirmed_at_ms={value} WHERE {key(i)};',
                           'cell.successor_activation_conflict')
            for assignments in (
                    'confirmed_at_ms=oly_cell.wall_ms()',
                    "installed_at_ms=oly_cell.wall_ms(),installed_principal_id=decode(repeat('33',16),'hex'),"
                    "installed_action='append',installed_command_id=decode(repeat('45',16),'hex'),"
                    "installed_request_digest=decode(repeat('88',32),'hex')"):
                reject(f'old_root_never_install_{i}_{assignments}',
                       f'UPDATE oly_cell.task_install_candidates SET {assignments} WHERE {key(i)};',
                       'cell.candidate_never_install')

        link = ("installed_epoch=1,installed_at_ms=0,"
                "installed_principal_id=decode(repeat('33',16),'hex'),installed_action='append',"
                "installed_command_id=decode(repeat('45',16),'hex'),"
                "installed_request_digest=decode(repeat('88',32),'hex')")
        prebind = f'UPDATE {activation_table} SET {link} WHERE {key(4)};'
        reject('prebinding_without_business_or_journal', prebind,
               'cell.successor_installation_unproven')
        reject('half_install_missing_epoch',
               f'UPDATE {activation_table} SET {link.replace("installed_epoch=1,", "")} WHERE {key(4)};',
               'cell.successor_activation_conflict')
        reject('confirm_outstanding',
               f'UPDATE {activation_table} SET confirmed_at_ms=0 WHERE {key(4)};',
               'cell.successor_activation_conflict')
        for name, wrong_link, message in (
                ('wrong_origin', link.replace("repeat('45',16)", "repeat('44',16)"),
                 'cell.successor_installation_unproven'),
                ('wrong_request_digest', link.replace("repeat('88',32)", "repeat('89',32)"),
                 'cell.successor_installation_unproven'),
                ('wrong_principal', link.replace("repeat('33',16)", "repeat('34',16)"),
                 'cell.successor_installation_unproven'),
                ('stale_installed_epoch', link.replace('installed_epoch=1', 'installed_epoch=2'),
                 'cell.stale_owner')):
            reject(name, f'UPDATE {activation_table} SET {wrong_link} WHERE {key(4)};', message)
        terminal_receipt = ("UPDATE oly_cell.receipts SET state='committed',"
                            "terminal_at_ms=oly_cell.wall_ms(),retain_until_ms=oly_cell.wall_ms()+2000000,"
                            "result_head_seq=1,result_state_revision=1,result_policy_revision=0,result_acl_revision=1 "
                            f'WHERE {receipt_key(4)};'
                            f"UPDATE oly_cell.inbox SET state='committed' WHERE {receipt_key(4)};")
        reject('activated_receipt_without_installedlink', terminal_receipt,
               'cell.candidate_never_install')
        reject('prebound_receipt_without_terminal_task_or_journal', prebind + terminal_receipt,
               'cell.successor_installation_unproven')
        terminal_task = (f"UPDATE oly_cell.tasks SET state='result',result=''::bytea WHERE {key(4)};"
                         f"UPDATE oly_cell.tasks SET state='terminal' WHERE {key(4)};")
        reject('activated_task_without_installedlink', terminal_task, 'cell.candidate_never_install')
        reject('prebound_terminal_task_without_journal', prebind + terminal_receipt + terminal_task,
               'cell.successor_installation_unproven')
        install_journal = f"""UPDATE oly_cell.task_result_journal j SET
            installed_at_ms=a.installed_at_ms,installed_principal_id=a.installed_principal_id,
            installed_action=a.installed_action,installed_command_id=a.installed_command_id,
            installed_request_digest=a.installed_request_digest
            FROM {activation_table} a
            WHERE (j.tenant_id,j.task_id,j.generation,j.attempt)=
                  (a.tenant_id,a.task_id,a.generation,a.attempt)
              AND j.tenant_id=decode(repeat('11',15)||'04','hex');"""
        missing_versions = terminal_receipt.replace(
            'result_head_seq=1,result_state_revision=1,result_policy_revision=0,result_acl_revision=1',
            'result_head_seq=NULL,result_state_revision=NULL,result_policy_revision=NULL,result_acl_revision=NULL')
        reject('terminal_receipt_all_result_versions_null',
               prebind + missing_versions + terminal_task + install_journal,
               'cell.successor_installation_unproven')
        # First construct a complete valid install and flush its queued proofs, then
        # change a dependency. This specifically exercises later IMMEDIATE events.
        complete_install = prebind + terminal_receipt + terminal_task + install_journal
        reject('install_then_immediate_then_origin_reconciliation', complete_install +
               'SET CONSTRAINTS ALL IMMEDIATE; UPDATE oly_cell.receipts '
               f'SET reconciliation_pending=true WHERE {receipt_key(4)};',
               'cell.successor_installation_unproven')
        reject('journal_without_installedlink',
               f"""UPDATE oly_cell.task_result_journal SET installed_at_ms=oly_cell.wall_ms(),
                   installed_principal_id=decode(repeat('33',16),'hex'),installed_action='append',
                   installed_command_id=decode(repeat('45',16),'hex'),
                   installed_request_digest=decode(repeat('88',32),'hex') WHERE {key(4)};""",
               'cell.candidate_never_install')
        # Tenant 3 has no activation: malformed bindings reach the real guard, not a PK collision.
        activation_insert = f"""INSERT INTO {activation_table}
            (tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,
             predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,
             activation_epoch,activated_at_ms)
            SELECT tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,
                   {{predecessor}},predecessor_batch_digest,{{candidate}},{{digest}},1,0
            FROM {proposal_table} WHERE {key(3)};"""
        exact = dict(predecessor='predecessor_id', candidate='candidate_id', digest='batch_digest')
        for name, overrides, message in (
                ('wrong_activation_predecessor', {'predecessor': "decode(repeat('cc',16),'hex')"},
                 'cell.successor_predecessor_not_prevented'),
                ('wrong_activation_candidate', {'candidate': "decode(repeat('dd',16),'hex')"},
                 'cell.successor_activation_conflict'),
                ('cross_tenant_proposal_digest', {'digest': "sha256(decode('00fe8104','hex'))"},
                 'cell.successor_activation_conflict')):
            reject(name, activation_insert.format(**dict(exact, **overrides)), message)
        # Prove current dependencies AFTER flushing every queued event. These operations
        # may not rely on a stale NEW tuple, or silently lose the OLD origin/task binding.
        for i in (5, 6):
            reject(f'immediate_then_reconciliation_{i}',
                   'SET CONSTRAINTS ALL IMMEDIATE; UPDATE oly_cell.receipts '
                   f'SET reconciliation_pending=true WHERE {receipt_key(i)};',
                   'cell.successor_installation_unproven')
        for i in (3, 4, 5, 6):
            reject(f'immediate_then_task_origin_rebinding_{i}',
                   'SET CONSTRAINTS ALL IMMEDIATE; UPDATE oly_cell.tasks '
                   f"SET origin_command_id=decode(repeat('44',16),'hex') WHERE {key(i)};",
                   'cell.candidate_never_install')
            reject(f'immediate_then_receipt_identity_rebinding_{i}',
                   'SET CONSTRAINTS ALL IMMEDIATE; UPDATE oly_cell.receipts '
                   f"SET command_id=decode(repeat('46',16),'hex') WHERE {receipt_key(i)};",
                   'cell.candidate_never_install')
        print(json.dumps({'successor_restored_guards': 'checked',
                          'successor_proof_after_set_constraints_immediate': 'checked',
                          'successor_guard_probe_writes': 'rolled back'}), flush=True)

    def test_full_backup_restore_and_negative_checks(self):
        dsn = os.environ['OLY_N4_INTEGRATION_DSN']
        from urllib.parse import unquote, urlsplit
        conn = b.connection(dsn, unquote(urlsplit(dsn).path[1:]))
        tools = b.Tools(os.environ['OLY_N4_PG_BIN'])
        fixture = b.create_database(tools, conn, 'oly_n4_fixture_')
        print(json.dumps({'fixture_database': fixture, 'retained': True}), flush=True)
        fixture_conn = dict(conn, PGDATABASE=fixture)
        fixture_env = b.environment(fixture_conn)
        for migration in sorted((Path(__file__).resolve().parent.parent / 'schema').glob('*.sql')):
            if migration.stem == '0014_admission_bytes':
                # A real count-only acceptance survives migration with its nonempty inbox.
                tools.sql(fixture_env, SEED_TENANTS.format(tenants='2'))
            tools.sql(fixture_env, migration.read_text(encoding='utf-8'))
        tools.sql(fixture_env, SEED)
        report = {}
        try:
            b.verify(fixture_conn, tools, report)
        finally:
            print(json.dumps(report, sort_keys=True), flush=True)
        self.assertEqual(report['status'], 'passed')
        for name in b.REQUIRED - {'schema_migrations', 'partitions'}:
            expected_rows = 12 if name == 'receipts' else (
                0 if name in ('admission_account_commands', 'worlds', 'world_owners',
                              'world_roles', 'world_grants', 'scenes', 'scene_participants',
                              'scene_presence', 'scene_visitor_grants', 'scene_messages',
                              'scene_message_moderation_events',
                              'scene_message_retention_policies',
                              'memory_scopes', 'memory_revisions', 'memory_overlays',
                              'memory_heads', 'memory_legacy_bindings', 'memory_commands',
                              'memory_scope_retention_policies', 'memory_forgets',
                              'admission_backlog_drain_commands',
                              'memory_search_docs', 'memory_search_terms', 'memory_entities',
                              'memory_predicates', 'memory_index_meta',
                              'budget_periods', 'budget_nodes', 'budget_entries',
                              'budget_reservations', 'budget_commands', 'budget_owners',
                              'budget_roles', 'budget_role_grants',
                              'lineage_sessions', 'lineage_cut_pins',
                              'lineage_cutpoints', 'lineage_commands',
                              'director_states', 'director_injections',
                              'director_recalls', 'director_commands',
                              'director_turns', 'director_turn_commands',
                              'director_cursors', 'director_cursor_commands',
                              'director_injection_recalls',
                              'director_memory_translations',
                              'director_batches', 'director_batch_items',
                              'director_autonomy_runs',
                              'entitlement_subscriptions', 'entitlement_translations',
                              'entitlement_role_translations', 'entitlement_commands',
                              'memory_shares', 'memory_embedding_records',
                              'memory_contexts', 'memory_context_items')
                else 6)
            self.assertEqual(report['verified']['tables']['oly_cell.' + name]['rows'], expected_rows)
        self.assertEqual(report['verified']['sequences']['public.n4_sequence'], [104, True])
        target_env = b.environment(conn, report['restore_database'])
        self.assertEqual(report['verified']['tables']['oly_cell.task_result_journal']['rows'], 6)
        candidates = report['verified']['tables']['oly_cell.task_install_candidates']
        self.assertEqual(candidates['rows'], 6)
        self.assertEqual(candidates['key'], ['tenant_id', 'task_id', 'generation', 'attempt'])
        self.assertEqual(report['verified']['migrations'], EXPECTED_MIGRATIONS)
        recovery_migration = [11, '0011_task_successor_recovery_index']
        account_key = ['tenant_id', 'partition_id', 'principal_id']
        self.assertEqual(report['verified']['tables']['oly_cell.admission_accounts']['key'], account_key)
        proposals = report['verified']['tables']['oly_cell.task_candidate_successor_proposals']
        self.assertEqual(proposals['rows'], 4)
        self.assertEqual(proposals['key'], ['tenant_id', 'task_id', 'generation', 'attempt'])
        activations = report['verified']['tables']['oly_cell.task_candidate_successor_activations']
        self.assertEqual(activations['rows'], 3)
        self.assertEqual(activations['key'], ['tenant_id', 'task_id', 'generation', 'attempt'])
        self.assertEqual(int(tools.sql(fixture_env,
            'SELECT count(DISTINCT partition_id) FROM oly_cell.stream_heads;')), 6)
        journal_states = """SELECT json_build_array(
            count(*) FILTER (WHERE installed_at_ms IS NULL),
            count(*) FILTER (WHERE installed_at_ms IS NOT NULL))
            FROM oly_cell.task_result_journal;"""
        # b.verify compares all columns of every discovered table, including schema8/9,
        # by complete primary key. Check source and restore state/proof counts too.
        candidate_states = """SELECT json_build_array(
            count(*) FILTER (WHERE c.installed_at_ms IS NULL AND c.confirmed_at_ms IS NULL
                             AND c.prevented_at_ms IS NULL AND c.prevention_epoch IS NULL
                             AND j.installed_at_ms IS NULL AND t.state='dispatching'),
            count(*) FILTER (WHERE c.installed_at_ms IS NOT NULL AND c.confirmed_at_ms IS NULL
                             AND c.prevented_at_ms IS NULL AND c.prevention_epoch IS NULL),
            count(*) FILTER (WHERE c.prevented_at_ms > 0 AND c.prevention_epoch=1
                             AND c.tenant_id=decode(repeat('11',15)||'03','hex')
                             AND c.installed_at_ms IS NULL AND c.confirmed_at_ms IS NULL
                             AND c.installed_principal_id IS NULL AND c.installed_action IS NULL
                             AND c.installed_command_id IS NULL AND c.installed_request_digest IS NULL
                             AND j.installed_at_ms IS NULL AND t.state='dispatching'
                             AND origin.state='accepted' AND origin.terminal_at_ms IS NULL
                             AND origin.required_permissions=1),
            count(*) FILTER (WHERE c.confirmed_at_ms IS NOT NULL),
            count(*) FILTER (WHERE c.batch_digest=sha256(c.batch_bytes)
                             AND c.batch_bytes=decode('00ff80'||right(encode(c.tenant_id,'hex'),2),'hex')),
            count(*) FILTER (WHERE j.payload_digest=c.original_payload_digest
                             AND j.payload_digest=sha256(j.payload)
                             AND t.generation=c.generation AND t.attempt=c.attempt),
            count(*) FILTER (WHERE c.installed_at_ms IS NOT NULL
                             AND j.installed_at_ms=c.installed_at_ms
                             AND j.installed_principal_id=c.installed_principal_id
                             AND j.installed_action=c.installed_action
                             AND j.installed_command_id=c.installed_command_id
                             AND j.installed_request_digest=c.installed_request_digest
                             AND t.state='terminal' AND t.result=r.result
                             AND r.state IN ('committed','denied','cancelled','failed')))
            FROM oly_cell.task_install_candidates c
            LEFT JOIN oly_cell.task_result_journal j
              ON (j.tenant_id,j.task_id,j.stream_id,j.partition_id,j.generation,j.attempt)=
                 (c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt)
            LEFT JOIN oly_cell.tasks t
              ON (t.tenant_id,t.task_id,t.stream_id,t.partition_id)=
                 (c.tenant_id,c.task_id,c.stream_id,c.partition_id)
            LEFT JOIN oly_cell.receipts origin
              ON (origin.tenant_id,origin.principal_id,origin.stream_id,origin.action,origin.command_id)=
                 (t.tenant_id,t.origin_principal_id,t.stream_id,t.origin_action,t.origin_command_id)
            LEFT JOIN oly_cell.receipts r
              ON (r.tenant_id,r.principal_id,r.stream_id,r.action,r.command_id,r.request_digest)=
                 (c.tenant_id,c.installed_principal_id,c.stream_id,c.installed_action,
                  c.installed_command_id,c.installed_request_digest);"""
        candidate_rows = """SELECT json_agg(json_build_array(
            encode(tenant_id,'hex'),encode(task_id,'hex'),generation,attempt,
            encode(stream_id,'hex'),encode(candidate_id,'hex'),encode(batch_bytes,'hex'),
            encode(batch_digest,'hex'),encode(original_payload_digest,'hex'),
            prevented_at_ms,prevention_epoch)
            ORDER BY tenant_id,task_id,generation,attempt)
            FROM oly_cell.task_install_candidates;"""
        proposal_rows = """SELECT json_agg(json_build_array(
            encode(tenant_id,'hex'),encode(task_id,'hex'),encode(stream_id,'hex'),partition_id,
            generation,attempt,encode(original_payload_digest,'hex'),encode(predecessor_id,'hex'),
            encode(predecessor_batch_digest,'hex'),encode(candidate_id,'hex'),
            encode(batch_digest,'hex'),encode(batch_bytes,'hex'),created_epoch,created_at_ms)
            ORDER BY tenant_id,task_id,generation,attempt)
            FROM oly_cell.task_candidate_successor_proposals;"""
        proposal_bindings = """SELECT json_build_array(
            count(*) FILTER (WHERE p.predecessor_id=c.candidate_id
                             AND p.predecessor_batch_digest=c.batch_digest
                             AND p.original_payload_digest=c.original_payload_digest
                             AND p.original_payload_digest=j.payload_digest
                             AND j.payload_digest=sha256(j.payload)
                             AND p.batch_digest=sha256(p.batch_bytes)
                             AND p.candidate_id<>c.candidate_id AND p.batch_digest<>c.batch_digest
                             AND p.batch_bytes<>c.batch_bytes),
            count(*) FILTER (WHERE p.created_epoch=1 AND p.created_epoch=c.prevention_epoch
                             AND p.created_at_ms>0 AND p.created_at_ms>=c.prevented_at_ms
                             AND c.prevented_at_ms>=c.created_at_ms),
            count(*) FILTER (WHERE c.prevented_at_ms IS NOT NULL
                             AND c.installed_at_ms IS NULL AND c.confirmed_at_ms IS NULL
                             AND j.installed_at_ms IS NULL AND t.state='dispatching'
                             AND origin.state='accepted' AND origin.terminal_at_ms IS NULL
                             AND origin.required_permissions=1
                             AND h.head_seq=1 AND h.state_revision=1 AND h.acl_revision=1
                             AND h.current_state=decode('00ff80','hex')))
            FROM oly_cell.task_candidate_successor_proposals p
            JOIN oly_cell.task_install_candidates c
              ON (c.tenant_id,c.task_id,c.stream_id,c.partition_id,c.generation,c.attempt)=
                 (p.tenant_id,p.task_id,p.stream_id,p.partition_id,p.generation,p.attempt)
            JOIN oly_cell.task_result_journal j
              ON (j.tenant_id,j.task_id,j.stream_id,j.partition_id,j.generation,j.attempt)=
                 (p.tenant_id,p.task_id,p.stream_id,p.partition_id,p.generation,p.attempt)
            JOIN oly_cell.tasks t
              ON (t.tenant_id,t.task_id,t.stream_id,t.partition_id)=
                 (p.tenant_id,p.task_id,p.stream_id,p.partition_id)
            JOIN oly_cell.receipts origin
              ON (origin.tenant_id,origin.principal_id,origin.stream_id,origin.action,origin.command_id)=
                 (t.tenant_id,t.origin_principal_id,t.stream_id,t.origin_action,t.origin_command_id)
            JOIN oly_cell.stream_heads h
              ON (h.tenant_id,h.stream_id,h.partition_id)=(p.tenant_id,p.stream_id,p.partition_id);"""
        source_candidates = json.loads(tools.sql(fixture_env, candidate_rows))
        expected_candidates = [
            ['11' * 15 + f'{i:02x}', '66' * 16, 2, 1, '22' * 16, 'aa' * 16,
             f'00ff80{i:02x}', hashlib.sha256(bytes.fromhex(f'00ff80{i:02x}')).hexdigest(),
             hashlib.sha256(bytes.fromhex('000aff80')).hexdigest(), None, None]
            for i in range(1, 7)]
        self.assertEqual(len(source_candidates), 6)
        for index in range(2, 6):
            self.assertIsInstance(source_candidates[index][9], int)
            self.assertGreater(source_candidates[index][9], 0)
            expected_candidates[index][9:] = [source_candidates[index][9], 1]
        self.assertEqual(source_candidates, expected_candidates)
        source_proposals = json.loads(tools.sql(fixture_env, proposal_rows))
        self.assertEqual(len(source_proposals), 4)
        expected_proposals = []
        for i, row in zip(range(3, 7), source_proposals):
            self.assertIsInstance(row[13], int)
            self.assertGreater(row[13], 0)  # INSERT supplied 0; guard replaces it.
            expected_proposals.append([
                '11' * 15 + f'{i:02x}', '66' * 16, '22' * 16, row[3], 2, 1,
                hashlib.sha256(bytes.fromhex('000aff80')).hexdigest(), 'aa' * 16,
                hashlib.sha256(bytes.fromhex(f'00ff80{i:02x}')).hexdigest(), 'bb' * 16,
                hashlib.sha256(bytes.fromhex(f'00fe81{i:02x}')).hexdigest(),
                f'00fe81{i:02x}', 1, row[13]])
        self.assertEqual(source_proposals, expected_proposals)
        full_key = ['tenant_id', 'task_id', 'generation', 'attempt']
        snapshot_keys = {
            'task_install_candidates': full_key,
            'task_candidate_successor_proposals': full_key,
            'task_candidate_successor_activations': full_key,
            'task_result_journal': full_key,
            'tasks': ['tenant_id', 'task_id'],
            'task_attempts': ['tenant_id', 'task_id', 'attempt'],
            'receipts': ['tenant_id', 'principal_id', 'stream_id', 'action', 'command_id'],
            'inbox': ['tenant_id', 'principal_id', 'stream_id', 'action', 'command_id'],
            'admission_accounts': account_key,
            'stream_heads': ['tenant_id', 'stream_id'],
        }
        exact_source = {table: fixture_rows(tools, fixture_env, table, keys)
                        for table, keys in snapshot_keys.items()}
        def hx(value):
            return '\\x' + value

        for i in range(1, 7):
            tenant = hx('11' * 15 + f'{i:02x}')
            rows = {table: [r for r in data if r['tenant_id'] == tenant]
                    for table, data in exact_source.items()}
            root, journal, task_row, head = [rows[name][0] for name in
                ('task_install_candidates', 'task_result_journal', 'tasks', 'stream_heads')]
            self.assertEqual(root['partition_id'], head['partition_id'])
            principal, stream = hx('33' * 16), hx('22' * 16)
            self.assertEqual(rows['admission_accounts'], [dict(
                tenant_id=tenant, partition_id=head['partition_id'], principal_id=principal,
                max_pending=10, pending=1 if i<=4 else 0,
                max_pending_bytes=5 if i in (4, 6) else None,
                pending_bytes=[3, 0, 5, 5, 0, 0][i-1], retired=False)])
            # Tenant 2 predates byte metering. For tenants 3..6 the two task
            # bytes belong to the accepted origin, including after its release.
            self.assertEqual(rows['inbox'][0]['canonical_input'], hx('000aff'))
            self.assertEqual(task_row['input'], hx('00ff'))
            self.assertEqual([[r[k] for k in ('principal_id', 'partition_id', 'stream_id',
                              'action', 'command_id', 'state', 'admission_metered', 'admission_bytes')]
                              for r in rows['receipts']], [
                [principal, head['partition_id'], stream, 'append', hx('44' * 16), 'committed', False, None],
                [principal, head['partition_id'], stream, 'append', hx('45' * 16),
                 'accepted' if i<=4 else 'committed', True, [3, None, 5, 5, 5, 5][i-1]]])
            self.assertEqual(head['partition_id'], expected_proposals[i-3][3] if i>=3
                             else root['partition_id'])
            self.assertEqual([head[k] for k in ('head_seq', 'state_revision', 'policy_revision',
                                              'acl_revision', 'current_state')],
                             [1, 1, 0, 1, hx('00ff80')])
            self.assertEqual(journal['payload'], hx('000aff80'))
            self.assertEqual(journal['payload_digest'], root['original_payload_digest'])
            self.assertEqual([task_row[k] for k in ('stream_id', 'partition_id', 'generation', 'attempt')],
                             [root[k] for k in ('stream_id', 'partition_id', 'generation', 'attempt')])
            self.assertGreaterEqual(journal['retained_at_ms'], root['created_at_ms'])
            self.assertEqual(rows['task_attempts'][0]['state'],
                             'result' if i in (2, 5, 6) else 'dispatching')
            self.assertEqual(rows['task_attempts'][0]['result'],
                             hx('00ab80') if i>=5 else hx('') if i==2 else None)
            if i<3:
                self.assertEqual(rows['task_candidate_successor_proposals'], [])
                self.assertEqual(rows['task_candidate_successor_activations'], [])
                continue
            proposal = rows['task_candidate_successor_proposals'][0]
            self.assertEqual([root[k] for k in ('installed_at_ms', 'installed_principal_id',
                'installed_action', 'installed_command_id', 'installed_request_digest', 'confirmed_at_ms')],
                [None] * 6)
            self.assertEqual(root['prevention_epoch'], 1)
            self.assertGreaterEqual(root['prevented_at_ms'], root['created_at_ms'])
            self.assertGreaterEqual(proposal['created_at_ms'], root['prevented_at_ms'])
            self.assertEqual(proposal['predecessor_id'], root['candidate_id'])
            self.assertEqual(proposal['predecessor_batch_digest'], root['batch_digest'])
            origin = next(r for r in rows['receipts'] if r['command_id'] == hx('45' * 16))
            self.assertEqual([origin[k] for k in ('principal_id', 'stream_id', 'action', 'partition_id',
                'request_digest', 'identity_version', 'issuer_generation', 'digest_version',
                'identity_authentication', 'required_permissions', 'reconciliation_pending')],
                [hx('33' * 16), hx('22' * 16), 'append', root['partition_id'], hx('88' * 32),
                 1, 1, 1, hx('77' * 32), 1, False])
            self.assertEqual([task_row[k] for k in ('origin_principal_id', 'origin_action', 'origin_command_id')],
                             [origin[k] for k in ('principal_id', 'action', 'command_id')])
            self.assertEqual([task_row['state'], origin['state']],
                             ['terminal', 'committed'] if i>=5 else ['dispatching', 'accepted'])
            if i==3:
                self.assertEqual(rows['task_candidate_successor_activations'], [])
                self.assertIsNone(journal['installed_at_ms'])
                self.assertIsNone(origin['terminal_at_ms'])
                continue
            activation = rows['task_candidate_successor_activations'][0]
            expected_activation = {k: proposal[k] for k in
                ('tenant_id', 'task_id', 'stream_id', 'partition_id', 'generation', 'attempt',
                 'original_payload_digest', 'predecessor_id', 'predecessor_batch_digest',
                 'candidate_id', 'batch_digest')}
            self.assertIsInstance(activation['activated_at_ms'], int)
            self.assertGreaterEqual(activation['activated_at_ms'], proposal['created_at_ms'])
            expected_activation.update(activation_epoch=1, activated_at_ms=activation['activated_at_ms'],
                installed_epoch=None, installed_at_ms=None, installed_principal_id=None,
                installed_action=None, installed_command_id=None, installed_request_digest=None,
                confirmed_at_ms=None)
            if i>=5:
                self.assertIsInstance(activation['installed_at_ms'], int)
                self.assertGreaterEqual(activation['installed_at_ms'], activation['activated_at_ms'])
                expected_activation.update(installed_epoch=1, installed_at_ms=activation['installed_at_ms'],
                    installed_principal_id=origin['principal_id'], installed_action=origin['action'],
                    installed_command_id=origin['command_id'], installed_request_digest=origin['request_digest'])
                self.assertEqual([journal[k] for k in ('installed_at_ms', 'installed_principal_id',
                    'installed_action', 'installed_command_id', 'installed_request_digest')],
                    [expected_activation[k] for k in ('installed_at_ms', 'installed_principal_id',
                    'installed_action', 'installed_command_id', 'installed_request_digest')])
                self.assertEqual(task_row['result'], hx('00ab80'))
                self.assertEqual(task_row['result'], origin['result'])
                self.assertEqual([origin[k] for k in ('result_head_seq', 'result_state_revision',
                    'result_policy_revision', 'result_acl_revision')], [1, 1, 0, 1])
                self.assertGreaterEqual(origin['terminal_at_ms'], activation['installed_at_ms'])
                self.assertGreaterEqual(origin['retain_until_ms'], origin['terminal_at_ms'])
            else:
                self.assertIsNone(journal['installed_at_ms'])
                self.assertIsNone(origin['terminal_at_ms'])
            if i==6:
                self.assertIsInstance(activation['confirmed_at_ms'], int)
                self.assertGreaterEqual(activation['confirmed_at_ms'], activation['installed_at_ms'])
                self.assertGreaterEqual(activation['confirmed_at_ms'], origin['terminal_at_ms'])
                expected_activation['confirmed_at_ms'] = activation['confirmed_at_ms']
            self.assertEqual(activation, expected_activation)  # Every frozen activation column.

        # Check each database against the intended DDL even if both schema hashes match.
        recovery_schema = """SELECT json_build_object(
            'migration', (SELECT json_build_array(version, candidate)
                          FROM oly_cell.schema_migrations WHERE version=11),
            'index', (SELECT pg_get_indexdef(i.indexrelid)
                      FROM pg_index i
                      WHERE i.indexrelid=to_regclass('oly_cell.task_candidate_successor_activations_unconfirmed')
                        AND i.indrelid='oly_cell.task_candidate_successor_activations'::regclass
                        AND i.indisvalid AND i.indisready AND i.indislive));"""
        expected_recovery_schema = {
            'migration': recovery_migration,
            'index': ('CREATE INDEX task_candidate_successor_activations_unconfirmed '
                      'ON oly_cell.task_candidate_successor_activations USING btree '
                      '(partition_id, tenant_id, stream_id, task_id, generation, attempt) '
                      'WHERE (confirmed_at_ms IS NULL)'),
        }

        admission_schema = """SELECT json_agg(json_build_array(
                table_name,column_name,data_type,is_nullable,column_default)
                ORDER BY table_name,column_name)
            FROM information_schema.columns WHERE table_schema='oly_cell'
              AND (table_name,column_name) IN (('admission_accounts','max_pending'),
                  ('admission_accounts','pending'),('receipts','admission_metered'),
                  ('admission_accounts','max_pending_bytes'),('admission_accounts','pending_bytes'),
                  ('admission_accounts','retired'),('receipts','admission_bytes'));"""

        def assert_restored_fixture(env):
            self.assertEqual(json.loads(tools.sql(env, admission_schema)), [
                ['admission_accounts', 'max_pending', 'bigint', 'NO', None],
                ['admission_accounts', 'max_pending_bytes', 'bigint', 'YES', None],
                ['admission_accounts', 'pending', 'bigint', 'NO', '0'],
                ['admission_accounts', 'pending_bytes', 'bigint', 'NO', '0'],
                ['admission_accounts', 'retired', 'boolean', 'NO', 'false'],
                ['receipts', 'admission_bytes', 'bigint', 'YES', None],
                ['receipts', 'admission_metered', 'boolean', 'NO', 'false']], env['PGDATABASE'])
            self.assertEqual(json.loads(tools.sql(env, recovery_schema)),
                             expected_recovery_schema, env['PGDATABASE'])
            self.assertEqual(json.loads(tools.sql(env, journal_states)), [3, 3])
            self.assertEqual(json.loads(tools.sql(env, candidate_states)), [1, 1, 1, 0, 6, 6, 1])
            self.assertEqual(json.loads(tools.sql(env, candidate_rows)), expected_candidates)
            self.assertEqual(json.loads(tools.sql(env, proposal_rows)), expected_proposals)
            self.assertEqual(json.loads(tools.sql(env, proposal_bindings)), [4, 4, 2])
            for table, keys in snapshot_keys.items():
                self.assertEqual(fixture_rows(tools, env, table, keys), exact_source[table], table)

        for env in (fixture_env, target_env):
            assert_restored_fixture(env)
            self.check_admission_guards(tools, env)
            self.check_synchronous_genesis(tools, env)
            for table in ('admission_accounts', 'receipts', 'inbox', 'tasks'):
                self.assertEqual(fixture_rows(tools, env, table, snapshot_keys[table]), exact_source[table],
                                 (env['PGDATABASE'], table))
        print(json.dumps({'admission_pending_by_tenant': [1, 1, 1, 1, 0, 0],
                          'admission_pending_bytes_by_tenant': [3, 0, 5, 5, 0, 0],
                          'admission_guard_probes': 'source and restore checked, rolled back',
                          'synchronous_genesis_probes': 'source and restore checked, rolled back',
                          'journal_scenarios': {'retained': 3, 'installed': 3},
                          'journal_rows_restored': 6,
                          'candidate_scenarios': {'pending': 1, 'installed_unconfirmed': 1,
                                                  'prevented': 4, 'confirmed': 0},
                          'candidate_rows_restored': 6,
                          'successor_proposal_rows_restored': 4,
                          'successor_activation_scenarios': {'activated_outstanding': 1,
                              'installed_unconfirmed': 1, 'confirmed': 1},
                          'successor_activation_rows_restored': 3,
                          'successor_proposal_root_binding': 'exact prevented roots; proposals immutable',
                          'candidate_bytes_scope': 'opaque SQL fixture; no adapter codec validity claim'}), flush=True)
        # Real constraint and business-trigger rejection, each separate transaction.
        for sql in [
            'INSERT INTO oly_cell.partitions SELECT * FROM oly_cell.partitions LIMIT 1;',
            'UPDATE oly_cell.quota_accounts SET limit_amount=-1;',
            'UPDATE oly_cell.facts SET payload=decode(\'ff\',\'hex\');',
            "UPDATE oly_cell.task_attempts SET state='terminal';",
            "UPDATE oly_cell.task_install_candidates SET batch_bytes=decode('01','hex');",
            'DELETE FROM oly_cell.task_install_candidates;',
            # Valid receipt FK but no terminal task/journal: deferred proof must fail.
            """UPDATE oly_cell.task_install_candidates SET installed_at_ms=created_at_ms,
                installed_principal_id=decode(repeat('33',16),'hex'), installed_action='append',
                installed_command_id=decode(repeat('44',16),'hex'),
                installed_request_digest=decode(repeat('88',32),'hex')
                WHERE installed_at_ms IS NULL AND prevented_at_ms IS NULL;"""]:
            with self.subTest(sql=sql), self.assertRaises(b.DrillError):
                tools.sql(target_env, sql)
        prevented_key = """tenant_id=decode(repeat('11',15)||'03','hex')
            AND task_id=decode(repeat('66',16),'hex') AND generation=2 AND attempt=1"""
        for name, assignments in [
            ('unprevent', 'prevented_at_ms=NULL, prevention_epoch=NULL'),
            ('rewrite_prevented_at', 'prevented_at_ms=prevented_at_ms+1'),
            ('rewrite_prevention_epoch', 'prevention_epoch=prevention_epoch+1'),
            ('rewrite_prevented_bytes', "batch_bytes=decode('01','hex'), batch_digest=sha256(decode('01','hex'))"),
            ('confirm_prevented', 'confirmed_at_ms=oly_cell.wall_ms()'),
            ('install_prevented', """installed_at_ms=oly_cell.wall_ms(),
                installed_principal_id=decode(repeat('33',16),'hex'), installed_action='append',
                installed_command_id=decode(repeat('44',16),'hex'),
                installed_request_digest=decode(repeat('88',32),'hex')"""),
            ('clear_prevention_and_install', """prevented_at_ms=NULL, prevention_epoch=NULL,
                installed_at_ms=oly_cell.wall_ms(),
                installed_principal_id=decode(repeat('33',16),'hex'), installed_action='append',
                installed_command_id=decode(repeat('44',16),'hex'),
                installed_request_digest=decode(repeat('88',32),'hex')""")]:
            with self.subTest(prevented_mutation=name), self.assertRaises(b.DrillError):
                tools.sql(target_env, f'UPDATE oly_cell.task_install_candidates SET {assignments} '
                                      f'WHERE {prevented_key};')
        # Capture the guard diagnostic, not just a generic failed INSERT/duplicate PK.
        # Each probe and its temporary function are rolled back; a no-op is a failure.
        def assert_guard(sql, message):
            self.assertEqual(constraint_probe(tools, target_env, sql), ['P0001', message])

        for assignments in [
                "batch_bytes=decode('01','hex'),batch_digest=sha256(decode('01','hex'))",
                "predecessor_id=decode(repeat('cc',16),'hex')",
                'created_epoch=created_epoch+1', 'created_at_ms=created_at_ms+1']:
            with self.subTest(proposal_update=assignments):
                assert_guard(f'UPDATE oly_cell.task_candidate_successor_proposals '
                             f'SET {assignments};', 'cell.successor_proposal_immutable')
        assert_guard('DELETE FROM oly_cell.task_candidate_successor_proposals;',
                     'cell.successor_proposal_immutable')
        # Tenant 1 has no proposal. Wrong predecessor and nonprevented-root probes
        # therefore cannot be satisfied by a duplicate-key rejection. Its root is
        # otherwise real, with the same task/result key shape as tenant 3.
        self.assertEqual(tools.sql(target_env, """SELECT count(*)
            FROM oly_cell.task_candidate_successor_proposals
            WHERE tenant_id=decode(repeat('11',15)||'01','hex');""").strip(), '0')
        proposal_insert = """INSERT INTO oly_cell.task_candidate_successor_proposals
            (tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,
             predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,batch_bytes,
             created_epoch,created_at_ms)
            SELECT c.tenant_id,c.task_id,{stream},c.partition_id,c.generation,c.attempt,
                   {original_digest},{predecessor},{predecessor_digest},
                   decode(repeat('bb',16),'hex'),sha256(decode('00fe8101','hex')),
                   decode('00fe8101','hex'),1,0
            FROM oly_cell.task_install_candidates c
            WHERE c.tenant_id=decode(repeat('11',15)||'01','hex');"""
        root_fields = dict(stream='c.stream_id', original_digest='c.original_payload_digest',
                           predecessor='c.candidate_id', predecessor_digest='c.batch_digest')
        for name, overrides, message in [
                ('nonprevented_root', {}, 'cell.successor_predecessor_not_prevented'),
                ('wrong_predecessor', {'predecessor': "decode(repeat('cc',16),'hex')"},
                 'cell.candidate_conflict'),
                ('cross_tenant_predecessor_digest',
                 {'predecessor_digest': "sha256(decode('00ff8003','hex'))"},
                 'cell.candidate_conflict'),
                ('wrong_original_digest',
                 {'original_digest': "sha256(decode('01','hex'))"},
                 'cell.result_installation_unproven'),
                ('cross_stream', {'stream': "decode(repeat('23',16),'hex')"},
                 'cell.task_scope_mismatch')]:
            with self.subTest(proposal_insert=name):
                assert_guard(proposal_insert.format(**dict(root_fields, **overrides)), message)
        # A retained proposal grants no installation/terminal authority. Check the
        # original root and its dependencies still reject installation after restore.
        for sql, message in [
                (f"""UPDATE oly_cell.task_install_candidates SET
                    installed_at_ms=oly_cell.wall_ms(),
                    installed_principal_id=decode(repeat('33',16),'hex'),installed_action='append',
                    installed_command_id=decode(repeat('44',16),'hex'),
                    installed_request_digest=decode(repeat('88',32),'hex')
                    WHERE {prevented_key};""", 'cell.candidate_never_install'),
                (f"""UPDATE oly_cell.task_result_journal SET installed_at_ms=oly_cell.wall_ms(),
                    installed_principal_id=decode(repeat('33',16),'hex'),installed_action='append',
                    installed_command_id=decode(repeat('45',16),'hex'),
                    installed_request_digest=decode(repeat('88',32),'hex')
                    WHERE {prevented_key};""", 'cell.candidate_never_install'),
                ("""UPDATE oly_cell.receipts SET state='committed',terminal_at_ms=oly_cell.wall_ms(),
                    retain_until_ms=oly_cell.wall_ms()+2000000
                    WHERE tenant_id=decode(repeat('11',15)||'03','hex')
                      AND principal_id=decode(repeat('33',16),'hex')
                      AND stream_id=decode(repeat('22',16),'hex') AND action='append'
                      AND command_id=decode(repeat('45',16),'hex');""",
                 'cell.candidate_never_install'),
                (f"""UPDATE oly_cell.tasks SET state='result',result=''::bytea WHERE {prevented_key};
                     UPDATE oly_cell.tasks SET state='terminal' WHERE {prevented_key};""",
                 'cell.candidate_never_install')]:
            with self.subTest(proposal_grants_no_authority=sql):
                assert_guard(sql, message)
        self.check_successor_restore_guards(tools, target_env)
        assert_restored_fixture(target_env)
        # ACL's missing-stream case reaches guard_acl first (P0002), not its FK.
        # quota_accounts has no BEFORE INSERT guard: valid fields plus a missing
        # partition reach the restored FK. Catch only to return SQLSTATE, preserving
        # the actual diagnostic without printing server errors/data/credentials.
        # The exception subtransaction and outer ROLLBACK leave no test writes.
        fk_state = tools.sql(target_env, """
            BEGIN;
            CREATE FUNCTION pg_temp.n4_fk_sqlstate() RETURNS text
            LANGUAGE plpgsql AS $$
            BEGIN
                INSERT INTO oly_cell.quota_accounts
                    (tenant_id,partition_id,principal_id,unit,limit_amount)
                SELECT decode(repeat('99',16),'hex'), candidate,
                       decode(repeat('97',16),'hex'), 'fk_probe', 1000
                FROM generate_series(0,65535) AS candidate
                WHERE NOT EXISTS (SELECT 1 FROM oly_cell.partitions p
                                  WHERE p.partition_id=candidate)
                LIMIT 1;
                RETURN 'no_error';
            EXCEPTION WHEN OTHERS THEN
                RETURN SQLSTATE;
            END $$;
            SELECT pg_temp.n4_fk_sqlstate();
            ROLLBACK;
        """).strip()
        self.assertEqual(fk_state, '23503', 'restored FK must reject the missing partition')
        print(json.dumps({'fk_sqlstate': fk_state, 'fk_probe': 'quota_accounts_missing_partition',
                          'migrations': report['verified']['migrations']}), flush=True)
        # Byte-metered inputs are immutable. Change scheduling metadata for the digest probe.
        tools.sql(target_env, 'UPDATE oly_cell.inbox SET ready_at_ms=ready_at_ms+1;')
        tools.sql(target_env, 'UPDATE public.n4_precision SET amount=amount+0.00000000000000000001;')
        tools.sql(target_env, "SELECT setval('public.n4_sequence',104,false);")
        tools.sql(target_env, 'ALTER TABLE public.n4_precision ADD CONSTRAINT n4_positive CHECK(id>0);')
        with b.Snapshot(tools, target_env) as changed:
            altered = b.manifest(changed, report['verified']['migrations'])
            altered['schema_sha256'] = b.schema_digest(tools, target_env, changed.snapshot)
        for name in ('oly_cell.inbox', 'public.n4_precision'):
            self.assertNotEqual(altered['tables'][name], report['verified']['tables'][name])
        self.assertEqual(altered['sequences']['public.n4_sequence'], [104, False])
        self.assertNotEqual(altered['schema_sha256'], report['verified']['schema_sha256'])
        with self.assertRaisesRegex(b.DrillError, 'tables, sequences, schema_sha256'):
            b.compare(report['verified'], altered)
        tools.sql(target_env, "UPDATE oly_cell.schema_migrations SET candidate='tampered' WHERE version=36;")
        with b.Snapshot(tools, target_env) as changed:
            with self.assertRaisesRegex(b.DrillError, 'migration'):
                b.manifest(changed, report['verified']['migrations'])
        print(json.dumps({'negative_checks': 'passed', 'target_modified_only_after_positive_verification': True}), flush=True)


if __name__ == '__main__':
    unittest.main()
