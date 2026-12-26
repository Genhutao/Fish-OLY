"""Opt-in process test. Run with python -I -B -m unittest discover -s scripts -p test_provision_cli.py.

Set OLY_PROVISION_TEST_EXE, OLY_N4_PG_BIN and OLY_N4_INTEGRATION_DSN (loopback
oly_continuous_test). Only a fresh UUID database is populated. It is retained.
"""
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile
import unittest

import verify_postgres_logical_backup as pg


@unittest.skipUnless(os.getenv('OLY_PROVISION_TEST_EXE'), 'set OLY_PROVISION_TEST_EXE for process test')
class ProvisionCli(unittest.TestCase):
    def invoke(self, config, status, code='provision.ok'):
        self.config.write_text(json.dumps(config), encoding='utf-8')
        result = subprocess.run([self.exe, '--config', str(self.config)], env=self.env,
                                capture_output=True, timeout=30)
        expected_exit, message = {
            'provisioned': (0, 'Authority provisioning confirmed.'),
            'replayed': (0, 'Authority provisioning confirmed.'),
            'not_committed': (3, 'Authority provisioning was not committed.'),
            'error': (2, 'Invalid provisioning input or unreadable input file.'),
        }[status]
        expected = dict(status=status, code=code, message=message)
        if status != 'error':
            expected['scope'] = {k: config[k] for k in ('tenant', 'partition', 'command', 'cell', 'epoch')}
        if expected_exit == 0:
            expected.update(quota_count=len(config['quotas']),
                            admission_account_count=len(config.get('admission_accounts', [])))
        self.assertEqual(result.returncode, expected_exit, code)
        # Compare the entire report. Never show unexpected child output in failure logs.
        output, other = (result.stderr, result.stdout) if expected_exit else (result.stdout, result.stderr)
        if other or output.splitlines() != [json.dumps(expected, separators=(',', ':')).encode()]:
            known = ('cell.identity_conflict', 'cell.admission_quota_conflict', 'cell.schema_upgrade_required',
                     'provision.not_committed', 'provision.open_failed', 'provision.invalid_config')
            observed = next((item for item in known if item.encode() in output), 'unrecognized')
            self.fail(f'unexpected CLI report or output channel for {code} (observed {observed})')

    def invoke_reconfigure(self, config, status, code='provision.ok'):
        self.config.write_text(json.dumps(config), encoding='utf-8')
        result = subprocess.run([self.exe, '--config', str(self.config)], env=self.env,
                                capture_output=True, timeout=30)
        expected_exit, message = {
            'reconfigured': (0, 'Admission account reconfiguration confirmed.'),
            'replayed': (0, 'Admission account reconfiguration confirmed.'),
            'not_committed': (3, 'Admission account reconfiguration was not committed.'),
            'error': (2, 'Invalid provisioning input or unreadable input file.'),
        }[status]
        expected = dict(status=status, code=code, message=message)
        if status != 'error':
            expected['scope'] = {k: config[k] for k in ('tenant', 'partition', 'command')}
        if expected_exit == 0:
            expected['change_count'] = len(config['changes'])
        self.assertEqual(result.returncode, expected_exit, code)
        output, other = (result.stderr, result.stdout) if expected_exit else (result.stdout, result.stderr)
        if other or output.splitlines() != [json.dumps(expected, separators=(',', ':')).encode()]:
            known = ('cell.identity_conflict', 'cell.admission_quota_conflict',
                     'cell.admission_account_missing', 'cell.admission_limit_below_usage',
                     'cell.schema_upgrade_required', 'provision.not_committed',
                     'provision.open_failed', 'provision.invalid_config')
            observed = next((item for item in known if item.encode() in output), 'unrecognized')
            self.fail(f'unexpected CLI reconfiguration report or output channel for {code} (observed {observed})')

    def test_upgrade_and_replay(self):
        self.exe = str(Path(os.environ['OLY_PROVISION_TEST_EXE']).resolve(strict=True))
        tools = pg.Tools(os.environ['OLY_N4_PG_BIN'])
        conn = pg.connection(os.environ['OLY_N4_INTEGRATION_DSN'], 'oly_continuous_test')
        name = pg.create_database(tools, conn, 'oly_provision_fixture_')
        print('Retained CLI fixture:', name)
        self.env = pg.environment(conn, name)
        # libpq gets only the new database name via the CLI, with the validated
        # loopback host, port and credentials supplied by the cleaned environment.
        self.env['OLY_PROVISION_DSN'] = 'dbname=' + name
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.config = Path(directory.name) / 'authority.json'
        self.config.with_name('issuer.hex').write_text(secrets.token_hex(32), encoding='ascii')

        def sql(statement):
            return tools.sql(self.env, statement).strip()

        def migrate(first, last):
            schema = Path(__file__).resolve().parents[1] / 'schema'
            for version in range(first, last + 1):
                path, = schema.glob(f'{version:04d}_*.sql')
                sql(path.read_text(encoding='utf-8'))

        migrate(1, 5)
        # Project v1 maps the low text bits to the high bits of byte zero.
        tenant = "decode('80'||repeat('00',15),'hex')"
        stream = "decode('40'||repeat('00',15),'hex')"
        partition = int(sql(f'SELECT oly_cell.partition_v1({tenant},{stream});'))
        now = int(sql('SELECT oly_cell.wall_ms();'))
        base = dict(schema=1, tenant='1'.zfill(26), cell='3'.zfill(26), command='4'.zfill(26),
                    partition=partition, epoch=1, quotas=[],
                    issuer=dict(generation=1, issue_from_ms=now, issue_until_ms=now+3600000,
                                max_window_ms=3600000, key_reference='fixture/issuer', key_file='issuer.hex'))
        accounts = [dict(principal=str(i+1).zfill(26), max_pending=i) for i in range(64)]
        accounts[-1]['max_pending'] = 2**63 - 1
        request = dict(base, command='5'.zfill(26), admission_accounts=accounts)
        self.invoke(base, 'provisioned')
        self.invoke(dict(base, admission_accounts=[]), 'replayed')
        self.invoke(dict(base, admission_accounts=accounts), 'not_committed', 'cell.identity_conflict')
        self.invoke(request, 'not_committed', 'cell.schema_upgrade_required')
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.authority_provisions;'), '1')
        migrate(6, 12)
        self.invoke(dict(base, admission_accounts=[]), 'replayed')
        for table, trigger in [('receipts', 'receipt_admission_marker'),
                               ('receipts', 'receipt_admission_account'),
                               ('admission_accounts', 'admission_account_guard')]:
            sql(f'ALTER TABLE oly_cell.{table} DISABLE TRIGGER {trigger};')
            try:
                self.invoke(request, 'not_committed', 'cell.schema_upgrade_required')
                self.assertEqual(sql('SELECT count(*) FROM oly_cell.authority_provisions;'), '1')
                self.assertEqual(sql('SELECT count(*) FROM oly_cell.admission_accounts;'), '0')
            finally:
                sql(f'ALTER TABLE oly_cell.{table} ENABLE TRIGGER {trigger};')
        self.invoke(request, 'provisioned')
        self.assertEqual(sql('SELECT count(*),min(max_pending),max(max_pending),sum(pending) '
                             'FROM oly_cell.admission_accounts;'), '64|0|9223372036854775807|0')
        # Exercise the database accounting triggers with a pending receipt/inbox pair.
        sql(f'INSERT INTO oly_cell.stream_heads(tenant_id,stream_id,partition_id) '
            f'VALUES ({tenant},{stream},{partition});')

        def add_pending(principal):
            sql(f"""BEGIN;
                WITH receipt AS (INSERT INTO oly_cell.receipts
                  (tenant_id,principal_id,stream_id,action,command_id,partition_id,identity_version,
                   issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,
                   digest_version,request_digest,state,required_permissions)
                  VALUES ({tenant},{principal},{stream},'fixture',{tenant},{partition},1,1,{now},{now+3600000},
                          decode(repeat('01',32),'hex'),1,decode(repeat('02',32),'hex'),'accepted',1)
                  RETURNING *)
                INSERT INTO oly_cell.inbox(tenant_id,principal_id,stream_id,action,command_id,
                                          ready_at_ms,input_schema,canonical_input)
                  SELECT tenant_id,principal_id,stream_id,action,command_id,accepted_at_ms,1,'input' FROM receipt;
                COMMIT;""")

        add_pending(stream)
        snapshot = 'SELECT principal_id,max_pending,pending,xmin FROM oly_cell.admission_accounts ORDER BY 1;'
        before = sql(snapshot)
        self.assertEqual(sql(f'SELECT pending FROM oly_cell.admission_accounts WHERE principal_id={stream};'), '1')
        self.invoke(dict(request, admission_accounts=accounts[::-1]), 'replayed')
        changed = dict(request, admission_accounts=[dict(accounts[0], max_pending=8), *accounts[1:]])
        self.invoke(changed, 'not_committed', 'cell.identity_conflict')
        self.invoke(dict(changed, command='6'.zfill(26)), 'not_committed', 'cell.admission_quota_conflict')
        for invalid in ([accounts[0]] * 2, accounts + [dict(principal='99'.zfill(26), max_pending=1)],
                        [dict(accounts[0], max_pending=-1)], [dict(accounts[0], max_pending=1.5)],
                        [dict(accounts[0], extra=1)]):
            self.invoke(dict(request, admission_accounts=invalid), 'error', 'provision.invalid_config')
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.authority_provisions;'), '2')
        self.assertEqual(sql(snapshot), before)

        # Use fresh principals so explicit limits never depend on changing an existing account.
        mixed = [dict(principal=str(i).zfill(26), max_pending=i) for i in range(100, 164)]
        mixed[0]['max_pending_bytes'] = 0
        mixed[1]['max_pending_bytes'] = 2**63 - 1
        byte_request = dict(base, command='7'.zfill(26), admission_accounts=mixed)
        self.invoke(byte_request, 'not_committed', 'cell.schema_upgrade_required')
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.authority_provisions;'), '2')
        self.assertEqual(sql(snapshot), before)

        migrate(13, 14)
        byte_snapshot = ('SELECT principal_id,max_pending,pending,max_pending_bytes,pending_bytes,xmin '
                         'FROM oly_cell.admission_accounts ORDER BY 1;')
        before_upgrade_request = sql(byte_snapshot)
        for table, trigger in [('inbox', 'inbox_admission_input'), ('tasks', 'task_admission_input'),
                               ('inbox', 'inbox_admission_guard'), ('tasks', 'task_admission_guard')]:
            with self.subTest(trigger=trigger):
                sql(f'ALTER TABLE oly_cell.{table} DISABLE TRIGGER {trigger};')
                try:
                    self.invoke(byte_request, 'not_committed', 'cell.schema_upgrade_required')
                    self.assertEqual(sql('SELECT count(*) FROM oly_cell.authority_provisions;'), '2')
                    self.assertEqual(sql(byte_snapshot), before_upgrade_request)
                finally:
                    sql(f'ALTER TABLE oly_cell.{table} ENABLE TRIGGER {trigger};')

        self.invoke(byte_request, 'provisioned')
        # Text suffixes 100 and 101 map to these byte prefixes under project v1.
        zero = "decode('0020'||repeat('00',14),'hex')"
        max_bytes_principal = "decode('8020'||repeat('00',14),'hex')"
        self.assertEqual(sql(f"""SELECT count(*),count(max_pending_bytes),sum(pending_bytes),
                                     count(*) FILTER (WHERE principal_id={zero} AND max_pending_bytes=0),
                                     count(*) FILTER (WHERE principal_id={max_bytes_principal}
                                                      AND max_pending_bytes=9223372036854775807)
                                FROM oly_cell.admission_accounts;"""), '128|2|0|1|1')
        self.assertEqual(sql(f'SELECT pending,pending_bytes FROM oly_cell.admission_accounts '
                             f'WHERE principal_id={stream};'), '1|0')
        add_pending(max_bytes_principal)
        self.assertEqual(sql(f'SELECT pending,pending_bytes FROM oly_cell.admission_accounts '
                             f'WHERE principal_id={max_bytes_principal};'), '1|5')
        metered = sql(byte_snapshot)
        self.invoke(dict(byte_request, admission_accounts=mixed[::-1]), 'replayed')
        changed_bytes = dict(byte_request, admission_accounts=[dict(mixed[0], max_pending_bytes=1), *mixed[1:]])
        self.invoke(changed_bytes, 'not_committed', 'cell.identity_conflict')
        self.invoke(dict(changed_bytes, command='8'.zfill(26)), 'not_committed', 'cell.admission_quota_conflict')
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.authority_provisions;'), '3')
        self.assertEqual(sql(byte_snapshot), metered)

        # Presence belongs to command identity. A new command skips comparison for omitted limits
        # even when another item in the same batch explicitly requests a byte limit.
        for index, command in [(0, '9'), (1, '10')]:
            omitted = [dict(item) for item in mixed]
            del omitted[index]['max_pending_bytes']
            self.invoke(dict(byte_request, admission_accounts=omitted), 'not_committed', 'cell.identity_conflict')
            self.invoke(dict(base, command=command.zfill(26), admission_accounts=omitted), 'provisioned')
            self.assertEqual(sql(byte_snapshot), metered)
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.authority_provisions;'), '5')

        # Schema 15 online reconfiguration and retirement through the real CLI process.
        p100 = str(100).zfill(26)
        p101 = str(101).zfill(26)
        reconfig = dict(schema=2, tenant=base['tenant'], partition=partition,
                        command='20'.zfill(26), changes=[
            dict(principal=p101, max_pending=105, max_pending_bytes=1000, retired=False,
                 expected_max_pending=101, expected_max_pending_bytes=2**63 - 1,
                 expected_retired=False),
            dict(principal=p100, max_pending=101, max_pending_bytes=None, retired=True,
                 expected_max_pending=100, expected_max_pending_bytes=0,
                 expected_retired=False)])
        self.invoke_reconfigure(reconfig, 'not_committed', 'cell.schema_upgrade_required')
        self.assertEqual(sql(f'SELECT count(*) FROM oly_cell.admission_accounts WHERE principal_id={zero} '
                             f'AND max_pending=100 AND max_pending_bytes=0;'), '1')
        migrate(15, 15)
        self.invoke_reconfigure(reconfig, 'reconfigured')
        self.assertEqual(sql(f'SELECT max_pending,COALESCE(max_pending_bytes::text,\'null\'),retired::text,'
                             f'pending,pending_bytes FROM oly_cell.admission_accounts WHERE principal_id={zero};'),
                         '101|null|true|0|0')
        self.assertEqual(sql(f'SELECT max_pending,max_pending_bytes,retired::text,pending,pending_bytes '
                             f'FROM oly_cell.admission_accounts WHERE principal_id={max_bytes_principal};'),
                         '105|1000|false|1|5')
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.admission_account_commands;'), '1')
        replay = dict(reconfig, changes=reconfig['changes'][::-1])
        self.invoke_reconfigure(replay, 'replayed')
        changed_reconfig = dict(reconfig, changes=[dict(reconfig['changes'][0], max_pending=106),
                                                   reconfig['changes'][1]])
        self.invoke_reconfigure(changed_reconfig, 'not_committed', 'cell.identity_conflict')
        stale_reconfig = dict(reconfig, command='21'.zfill(26), changes=[
            dict(reconfig['changes'][1], expected_max_pending=100, expected_max_pending_bytes=0)])
        self.invoke_reconfigure(stale_reconfig, 'not_committed', 'cell.admission_quota_conflict')
        below = dict(reconfig, command='22'.zfill(26), changes=[
            dict(principal=p101, max_pending=0, max_pending_bytes=1000, retired=False,
                 expected_max_pending=105, expected_max_pending_bytes=1000, expected_retired=False)])
        self.invoke_reconfigure(below, 'not_committed', 'cell.admission_limit_below_usage')
        below_bytes = dict(reconfig, command='23'.zfill(26), changes=[
            dict(principal=p101, max_pending=105, max_pending_bytes=4, retired=False,
                 expected_max_pending=105, expected_max_pending_bytes=1000, expected_retired=False)])
        self.invoke_reconfigure(below_bytes, 'not_committed', 'cell.admission_limit_below_usage')
        tighten = dict(reconfig, command='24'.zfill(26), changes=[
            dict(principal=p101, max_pending=1, max_pending_bytes=5, retired=True,
                 expected_max_pending=105, expected_max_pending_bytes=1000, expected_retired=False)])
        self.invoke_reconfigure(tighten, 'reconfigured')
        self.assertEqual(sql(f'SELECT max_pending,max_pending_bytes,retired::text,pending,pending_bytes '
                             f'FROM oly_cell.admission_accounts WHERE principal_id={max_bytes_principal};'),
                         '1|5|true|1|5')
        incomplete = dict(reconfig, command='25'.zfill(26), changes=[
            {k: v for k, v in reconfig['changes'][0].items() if k != 'expected_retired'}])
        self.invoke_reconfigure(incomplete, 'error', 'provision.invalid_config')
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.admission_account_commands;'), '2')

        # Schema 3 is a read-only audit: two pending receipts (one count-only from
        # before migration 14 and one metered with 5 input bytes) and no drift.
        audit_config = dict(schema=3, tenant=base['tenant'], partition=partition)
        expected_clean = dict(
            status='clean', code='provision.ok',
            message='Admission account audit is clean.',
            scope=dict(tenant=base['tenant'], partition=partition),
            accounts=dict(total=128, retired=2, pending=2, pending_bytes=5),
            receipts=dict(metered_pending=2, metered_pending_bytes=5,
                          count_only_pending=1, unmetered_pending=0,
                          unmetered_pending_input_bytes=0, overdue_pending=0),
            checks=dict(account_count_mismatch=0, account_bytes_mismatch=0,
                        receipt_bytes_mismatch=0))
        self.config.write_text(json.dumps(audit_config), encoding='utf-8')
        result = subprocess.run([self.exe, '--config', str(self.config)], env=self.env,
                                capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0)
        self.assertEqual(result.stderr, b'')
        self.assertEqual(result.stdout.splitlines(),
                         [json.dumps(expected_clean, separators=(',', ':')).encode()])
        for bad in [
            dict(audit_config, extra=True),
            {k: v for k, v in audit_config.items() if k != 'partition'},
            dict(audit_config, partition=65536),
            dict(audit_config, schema=4),
        ]:
            self.config.write_text(json.dumps(bad), encoding='utf-8')
            result = subprocess.run([self.exe, '--config', str(self.config)], env=self.env,
                                    capture_output=True, timeout=30)
            expected = dict(status='error', code='provision.invalid_config',
                            message='Invalid provisioning input or unreadable input file.')
            self.assertEqual(result.returncode, 2)
            self.assertEqual(result.stdout, b'')
            self.assertEqual(result.stderr.splitlines(),
                             [json.dumps(expected, separators=(',', ':')).encode()])
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.admission_account_commands;'), '2')
        self.assertEqual(sql('SELECT pending,pending_bytes FROM oly_cell.admission_accounts '
                             f'WHERE principal_id={max_bytes_principal};'), '1|5')

        # Schema 4: bounded legacy backlog drain through the real CLI process.
        def run_drain(config):
            self.config.write_text(json.dumps(config), encoding='utf-8')
            return subprocess.run([self.exe, '--config', str(self.config)], env=self.env,
                                  capture_output=True, timeout=30)

        def drain_scope(config):
            return {k: config[k] for k in ('tenant', 'partition', 'command', 'epoch',
                                           'before_ms', 'retention_ms', 'limit')}

        before_ms = int(sql('SELECT oly_cell.wall_ms();'))
        drain = dict(schema=4, tenant=base['tenant'], partition=partition,
                     command='30'.zfill(26), epoch=1, before_ms=before_ms,
                     retention_ms=60000, limit=8)
        result = run_drain(drain)
        expected_gate = dict(status='not_committed', code='cell.schema_upgrade_required',
                             message='Legacy backlog drain was not committed.',
                             scope=drain_scope(drain))
        self.assertEqual(result.returncode, 3)
        self.assertEqual(result.stdout, b'')
        self.assertEqual(result.stderr.splitlines(),
                         [json.dumps(expected_gate, separators=(',', ':')).encode()])
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.schema_migrations WHERE version=34;'), '0')

        migrate(16, 40)
        drain['before_ms'] = int(sql('SELECT oly_cell.wall_ms();'))
        # Schema 3 audit before draining: one count-only pending receipt is legacy backlog.
        def audit_state():
            audit = dict(schema=3, tenant=base['tenant'], partition=partition)
            self.config.write_text(json.dumps(audit), encoding='utf-8')
            result = subprocess.run([self.exe, '--config', str(self.config)], env=self.env,
                                    capture_output=True, timeout=30)
            self.assertEqual(result.returncode, 0)
            self.assertEqual(result.stderr, b'')
            return json.loads(result.stdout)

        before_drain = audit_state()
        self.assertEqual(before_drain['receipts']['count_only_pending'], 1)
        self.assertEqual(before_drain['receipts']['unmetered_pending'], 0)

        result = run_drain(drain)
        expected_counts = dict(scanned=1, drained=1, skipped_evidence=0, skipped=0, deferred=0)
        expected_drained = dict(status='drained', code='provision.ok',
                                message='Legacy backlog drain confirmed.',
                                scope=drain_scope(drain), counts=expected_counts)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, b'')
        self.assertEqual(result.stdout.splitlines(),
                         [json.dumps(expected_drained, separators=(',', ':')).encode()])
        self.assertEqual(sql('SELECT count(*) FROM oly_cell.admission_backlog_drain_commands;'), '1')

        result = run_drain(drain)
        expected_replayed = dict(status='replayed', code='provision.ok',
                                 message='Legacy backlog drain replayed.',
                                 scope=drain_scope(drain), counts=expected_counts)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stderr, b'')
        self.assertEqual(result.stdout.splitlines(),
                         [json.dumps(expected_replayed, separators=(',', ':')).encode()])
        conflict = dict(drain, limit=7)
        result = run_drain(conflict)
        expected_conflict = dict(status='not_committed', code='cell.identity_conflict',
                                 message='Legacy backlog drain was not committed.',
                                 scope=drain_scope(conflict))
        self.assertEqual(result.returncode, 3)
        self.assertEqual(result.stdout, b'')
        self.assertEqual(result.stderr.splitlines(),
                         [json.dumps(expected_conflict, separators=(',', ':')).encode()])
        after_drain = audit_state()
        self.assertEqual(after_drain['receipts']['count_only_pending'], 0)
        self.assertEqual(after_drain['receipts']['metered_pending'], 1)
        self.assertEqual(after_drain['accounts']['pending'], 1)
        self.assertEqual(after_drain['checks'], before_drain['checks'])
