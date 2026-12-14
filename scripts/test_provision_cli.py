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
        sql(f"""BEGIN;
            INSERT INTO oly_cell.stream_heads(tenant_id,stream_id,partition_id)
              VALUES ({tenant},{stream},{partition});
            WITH receipt AS (INSERT INTO oly_cell.receipts
              (tenant_id,principal_id,stream_id,action,command_id,partition_id,identity_version,
               issuer_generation,issued_at_ms,admission_until_ms,identity_authentication,
               digest_version,request_digest,state,required_permissions)
              VALUES ({tenant},{stream},{stream},'fixture',{tenant},{partition},1,1,{now},{now+3600000},
                      decode(repeat('01',32),'hex'),1,decode(repeat('02',32),'hex'),'accepted',1)
              RETURNING *)
            INSERT INTO oly_cell.inbox(tenant_id,principal_id,stream_id,action,command_id,
                                      ready_at_ms,input_schema,canonical_input)
              SELECT tenant_id,principal_id,stream_id,action,command_id,accepted_at_ms,1,'input' FROM receipt;
            COMMIT;""")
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
