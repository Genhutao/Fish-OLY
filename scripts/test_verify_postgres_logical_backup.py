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


# Three tenants share stream/principal/command/task IDs: truncated identity comparison
# cannot prove this fixture. All source writes below target our newly created UUID DB.
SEED = r"""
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
FOR i IN 1..3 LOOP
 t := decode(repeat('11',15)||lpad(to_hex(i),2,'0'),'hex');
 part := oly_cell.partition_v1(t,s); now_ms := oly_cell.wall_ms();
 INSERT INTO oly_cell.partitions(partition_id,cell_id,owner_epoch,phase)
 VALUES(part,t,1,'active') ON CONFLICT DO NOTHING;
 INSERT INTO oly_cell.identity_issuers VALUES(t,1,'external-keyring-reference',0,now_ms+1000000,2000000,true);
 INSERT INTO oly_cell.stream_heads(tenant_id,stream_id,partition_id) VALUES(t,s,part);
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
 VALUES(t,ticket,part,p,'credits',p,s,'append',CASE WHEN i=3 THEN pending ELSE c END,10);
 UPDATE oly_cell.charge_reservations SET state='settled',actual_amount=4,settled_at_ms=now_ms
 WHERE tenant_id=t AND ticket_id= ticket;
 INSERT INTO oly_cell.tasks(tenant_id,task_id,stream_id,partition_id,origin_principal_id,
 origin_action,origin_command_id,ready_at_ms,ticket_id,input)
 -- The prevented task must retain a nonterminal origin; c is already committed.
 VALUES(t,task,s,part,p,'append',CASE WHEN i=3 THEN pending ELSE c END,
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
 ELSIF i=3 THEN
  -- Migration 0008 validates current owner/ACL/lifecycle and the accepted origin.
  -- The journal remains outstanding; prevention never installs or confirms it.
  UPDATE oly_cell.task_install_candidates
   SET prevented_at_ms=oly_cell.wall_ms(),prevention_epoch=1
  WHERE tenant_id=t AND task_id=task AND generation=2 AND attempt=1;
  -- Migration 0009 retains one immutable successor proposal for this prevented
  -- root/result key. Opaque SQL bytes are evidence, not an OLYB/installable batch.
  proposal_bytes := decode('00fe8103','hex');
  INSERT INTO oly_cell.task_candidate_successor_proposals
  (tenant_id,task_id,stream_id,partition_id,generation,attempt,original_payload_digest,
   predecessor_id,predecessor_batch_digest,candidate_id,batch_digest,batch_bytes,
   created_epoch,created_at_ms)
  VALUES(t,task,s,part,2,1,sha256(decode('000aff80','hex')),
         candidate,sha256(candidate_bytes),decode(repeat('bb',16),'hex'),
         sha256(proposal_bytes),proposal_bytes,1,0);
  -- The guard supplies created_at_ms; no candidate installation or head change.
 END IF;
END LOOP;
END $$;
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
            tools.sql(fixture_env, migration.read_text(encoding='utf-8'))
        tools.sql(fixture_env, SEED)
        report = {}
        try:
            b.verify(fixture_conn, tools, report)
        finally:
            print(json.dumps(report, sort_keys=True), flush=True)
        self.assertEqual(report['status'], 'passed')
        for name in b.REQUIRED - {'schema_migrations', 'partitions'}:
            self.assertEqual(report['verified']['tables']['oly_cell.' + name]['rows'],
                             6 if name == 'receipts' else 3)
        self.assertEqual(report['verified']['sequences']['public.n4_sequence'], [104, True])
        target_env = b.environment(conn, report['restore_database'])
        self.assertEqual(report['verified']['tables']['oly_cell.task_result_journal']['rows'], 3)
        candidates = report['verified']['tables']['oly_cell.task_install_candidates']
        self.assertEqual(candidates['rows'], 3)
        self.assertEqual(candidates['key'], ['tenant_id', 'task_id', 'generation', 'attempt'])
        self.assertIn([7, '0007_task_install_candidates'], report['verified']['migrations'])
        self.assertIn([8, '0008_task_candidate_prevention'], report['verified']['migrations'])
        self.assertIn([9, '0009_task_candidate_successor_proposals'], report['verified']['migrations'])
        proposals = report['verified']['tables']['oly_cell.task_candidate_successor_proposals']
        self.assertEqual(proposals['rows'], 1)
        self.assertEqual(proposals['key'], ['tenant_id', 'task_id', 'generation', 'attempt'])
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
            for i in range(1, 4)]
        self.assertEqual(len(source_candidates), 3)
        self.assertIsInstance(source_candidates[2][9], int)
        self.assertGreater(source_candidates[2][9], 0)
        expected_candidates[2][9:] = [source_candidates[2][9], 1]
        self.assertEqual(source_candidates, expected_candidates)
        source_proposals = json.loads(tools.sql(fixture_env, proposal_rows))
        self.assertEqual(len(source_proposals), 1)
        proposal_created_at = source_proposals[0][13]
        self.assertIsInstance(proposal_created_at, int)
        self.assertGreater(proposal_created_at, 0)  # INSERT supplied 0; guard must replace it.
        proposal_partition = int(tools.sql(fixture_env, """SELECT oly_cell.partition_v1(
            decode(repeat('11',15)||'03','hex'),decode(repeat('22',16),'hex'));"""))
        expected_proposals = [[
            '11' * 15 + '03', '66' * 16, '22' * 16, proposal_partition, 2, 1,
            hashlib.sha256(bytes.fromhex('000aff80')).hexdigest(), 'aa' * 16,
            hashlib.sha256(bytes.fromhex('00ff8003')).hexdigest(), 'bb' * 16,
            hashlib.sha256(bytes.fromhex('00fe8103')).hexdigest(), '00fe8103', 1,
            proposal_created_at]]
        self.assertEqual(source_proposals, expected_proposals)
        for env in (fixture_env, target_env):
            self.assertEqual(json.loads(tools.sql(env, journal_states)), [2, 1])
            self.assertEqual(json.loads(tools.sql(env, candidate_states)), [1, 1, 1, 0, 3, 3, 1])
            self.assertEqual(json.loads(tools.sql(env, candidate_rows)), expected_candidates)
            self.assertEqual(json.loads(tools.sql(env, proposal_rows)), expected_proposals)
            self.assertEqual(json.loads(tools.sql(env, proposal_bindings)), [1, 1, 1])
        print(json.dumps({'journal_scenarios': {'retained': 2, 'installed': 1},
                          'journal_rows_restored': 3,
                          'candidate_scenarios': {'pending': 1, 'installed_unconfirmed': 1,
                                                  'prevented': 1, 'confirmed': 0},
                          'candidate_rows_restored': 3,
                          'successor_proposal_rows_restored': 1,
                          'successor_proposal_root_binding': 'exact prevented root; no installation or head switch',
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
            probe = tools.sql(target_env, f"""
                BEGIN;
                CREATE FUNCTION pg_temp.n4_proposal_guard() RETURNS json
                LANGUAGE plpgsql AS $$
                DECLARE affected bigint;
                BEGIN
                    EXECUTE {b.literal(sql)};
                    GET DIAGNOSTICS affected = ROW_COUNT;
                    SET CONSTRAINTS ALL IMMEDIATE;
                    RETURN json_build_array('no_error',affected);
                EXCEPTION WHEN OTHERS THEN
                    RETURN json_build_array(SQLSTATE,SQLERRM);
                END $$;
                SELECT pg_temp.n4_proposal_guard();
                ROLLBACK;
            """)
            self.assertEqual(json.loads(probe), ['P0001', message])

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
        for sql in [
                f"""UPDATE oly_cell.task_install_candidates SET
                    installed_at_ms=oly_cell.wall_ms(),
                    installed_principal_id=decode(repeat('33',16),'hex'),installed_action='append',
                    installed_command_id=decode(repeat('44',16),'hex'),
                    installed_request_digest=decode(repeat('88',32),'hex')
                    WHERE {prevented_key};""",
                f"""UPDATE oly_cell.task_result_journal SET installed_at_ms=oly_cell.wall_ms(),
                    installed_principal_id=decode(repeat('33',16),'hex'),installed_action='append',
                    installed_command_id=decode(repeat('45',16),'hex'),
                    installed_request_digest=decode(repeat('88',32),'hex')
                    WHERE {prevented_key};""",
                """UPDATE oly_cell.receipts SET state='committed',terminal_at_ms=oly_cell.wall_ms()
                    WHERE tenant_id=decode(repeat('11',15)||'03','hex')
                      AND principal_id=decode(repeat('33',16),'hex')
                      AND stream_id=decode(repeat('22',16),'hex') AND action='append'
                      AND command_id=decode(repeat('45',16),'hex');"""]:
            with self.subTest(proposal_grants_no_authority=sql):
                assert_guard(sql, 'cell.candidate_never_install')
        self.assertEqual(json.loads(tools.sql(target_env, proposal_rows)), expected_proposals)
        self.assertEqual(json.loads(tools.sql(target_env, proposal_bindings)), [1, 1, 1])
        self.assertEqual(json.loads(tools.sql(target_env, candidate_rows)), expected_candidates)
        self.assertEqual(json.loads(tools.sql(target_env, candidate_states)), [1, 1, 1, 0, 3, 3, 1])
        self.assertEqual(json.loads(tools.sql(target_env, journal_states)), [2, 1])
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
        tools.sql(target_env, "UPDATE oly_cell.inbox SET canonical_input=decode('01','hex');")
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
        tools.sql(target_env, "UPDATE oly_cell.schema_migrations SET candidate='tampered' WHERE version=4;")
        with b.Snapshot(tools, target_env) as changed:
            with self.assertRaisesRegex(b.DrillError, 'migration'):
                b.manifest(changed, report['verified']['migrations'])
        print(json.dumps({'negative_checks': 'passed', 'target_modified_only_after_positive_verification': True}), flush=True)


if __name__ == '__main__':
    unittest.main()
