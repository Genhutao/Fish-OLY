"""Run: python -m unittest discover -s scripts -p 'test_provision_postgres_runtime_role.py' -v

Opt-in real role test:
  OLY_RUNTIME_ROLE_DSN=<dedicated loopback PostgreSQL URL>
  OLY_RUNTIME_ROLE_PG_BIN=<absolute PostgreSQL client directory>
Creates a temporary NOLOGIN role and drops it in cleanup; no business rows are changed.
"""
import importlib.util
import os
from pathlib import Path
import subprocess
import unittest
from unittest import mock
import uuid

spec = importlib.util.spec_from_file_location(
    'runtime_role', Path(__file__).with_name('provision_postgres_runtime_role.py'))
r = importlib.util.module_from_spec(spec)
spec.loader.exec_module(r)


class UnitTests(unittest.TestCase):
    def test_role_name_validation(self):
        self.assertEqual(r.validate_role('oly_cell_runtime'), 'oly_cell_runtime')
        for bad in ['', 'Upper', 'a-b', 'a b', 'a"b', '1role', 'pg_evolve',
                    'a' * 64, 'a;drop', None]:
            with self.subTest(role=bad), self.assertRaises(r.RoleError):
                r.validate_role(bad)

    def test_dsn_and_environment_remove_overrides(self):
        conn = r.connection('postgresql://postgres@127.0.0.1:55432/oly_continuous_test')
        self.assertEqual(conn['PGDATABASE'], 'oly_continuous_test')
        for bad in ['postgresql://@127.0.0.1:1/a', 'postgresql://u@localhost/a',
                    'postgresql://u@127.0.0.1:1/a?options=-c%20role%3Dpostgres',
                    'postgresql://u@127.0.0.1:1/a#frag', 'mysql://u@127.0.0.1:1/a']:
            with self.subTest(dsn=bad), self.assertRaises(r.RoleError):
                r.connection(bad)
        with mock.patch.dict(os.environ, {'PGSERVICE': 'prod', 'PGHOSTADDR': 'remote',
                                            'SECRET_DSN': 'postgresql://u:p@127.0.0.1:1/a_test'}):
            env = r.environment(conn)
        self.assertNotIn('PGSERVICE', env)
        self.assertNotIn('PGHOSTADDR', env)
        self.assertNotIn('SECRET_DSN', env)
        self.assertNotIn('postgresql://', ' '.join(env.values()))

    def test_sql_grants_least_privilege(self):
        sql = r.provisioning_sql('oly_runtime')
        self.assertIn('NOLOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE', sql)
        self.assertIn('REVOKE ALL ON ALL FUNCTIONS IN SCHEMA oly_cell FROM PUBLIC;', sql)
        self.assertIn('GRANT SELECT, INSERT, UPDATE ON ALL TABLES IN SCHEMA oly_cell', sql)
        self.assertIn('REVOKE INSERT, UPDATE, DELETE, TRUNCATE, REFERENCES, TRIGGER ON '
                      'oly_cell."schema_migrations", oly_cell."partitions"', sql)
        self.assertIn('GRANT EXECUTE ON ALL FUNCTIONS IN SCHEMA oly_cell', sql)
        self.assertIn('REVOKE CREATE ON SCHEMA oly_cell', sql)
        with self.assertRaises(r.RoleError):
            r.provisioning_sql('bad;role')

    def test_external_errors_do_not_echo_credentials(self):
        for failure in [
            subprocess.CompletedProcess([], 1, '', 'postgresql://u:secret@host/db password=secret'),
            subprocess.TimeoutExpired(['postgresql://u:secret@host/db'], 1),
        ]:
            with mock.patch.object(subprocess, 'run') as run:
                if isinstance(failure, Exception):
                    run.side_effect = failure
                else:
                    run.return_value = failure
                with self.assertRaises(r.RoleError) as raised:
                    r.run_psql('/explicit/psql', {'PGDATABASE': 'x'}, 'SELECT 1')
                self.assertNotIn('secret', str(raised.exception))


@unittest.skipUnless(os.environ.get('OLY_RUNTIME_ROLE_DSN') and
                     os.environ.get('OLY_RUNTIME_ROLE_PG_BIN'),
                     'OLY_RUNTIME_ROLE_DSN/OLY_RUNTIME_ROLE_PG_BIN not configured')
class IntegrationTests(unittest.TestCase):
    def setUp(self):
        self.dsn = os.environ['OLY_RUNTIME_ROLE_DSN']
        self.pg_bin = os.environ['OLY_RUNTIME_ROLE_PG_BIN']
        self.conn = r.connection(self.dsn)
        if (self.conn['PGHOST'] not in ('127.0.0.1', '::1') or
                not self.conn['PGDATABASE'].endswith('_test')):
            self.skipTest('role integration requires explicit loopback *_test DSN')
        self.env = r.environment(self.conn)
        self.psql = r.psql_path(self.pg_bin)

    def test_role_grants_and_denials_are_real(self):
        role = 'oly_rt_' + uuid.uuid4().hex[:16]
        try:
            first = r.provision(self.dsn, self.pg_bin, role)
            self.assertEqual(first['role'], role)
            # Rerun must be idempotent and preserve NOLOGIN restricted attributes.
            r.provision(self.dsn, self.pg_bin, role)
            attrs = r.run_psql(self.psql, self.env,
                "SELECT rolsuper::text || '|' || rolcreatedb::text || '|' || "
                "rolcreaterole::text || '|' || rolcanlogin::text || '|' || "
                "rolreplication::text || '|' || rolbypassrls::text "
                "FROM pg_roles WHERE rolname = '" + role + "';")
            self.assertEqual(attrs.strip(), 'false|false|false|false|false|false')

            r.run_psql(self.psql, self.env, f"""
SET ROLE {r.ident(role)};
DO $check$
BEGIN
    IF current_user <> {role!r} THEN RAISE EXCEPTION 'role switch failed'; END IF;
    IF NOT has_schema_privilege(current_user, 'oly_cell', 'USAGE') THEN
        RAISE EXCEPTION 'missing schema usage'; END IF;
    IF has_schema_privilege(current_user, 'oly_cell', 'CREATE') THEN
        RAISE EXCEPTION 'unexpected schema create'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.receipts', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.receipts', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.tasks', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.admission_accounts', 'UPDATE') THEN
        RAISE EXCEPTION 'missing operational DML'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.schema_migrations', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.schema_migrations', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.partitions', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.partitions', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.identity_issuers', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.identity_issuers', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.authority_provisions', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.admission_account_commands', 'INSERT') THEN
        RAISE EXCEPTION 'unexpected admin-table write'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.receipts', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.receipts', 'TRUNCATE') OR
       has_table_privilege(current_user, 'oly_cell.receipts', 'TRIGGER') OR
       has_table_privilege(current_user, 'oly_cell.receipts', 'SELECT WITH GRANT OPTION') THEN
        RAISE EXCEPTION 'unexpected destructive or grant privilege'; END IF;
    IF NOT has_function_privilege(current_user, 'oly_cell.wall_ms()', 'EXECUTE') THEN
        RAISE EXCEPTION 'missing function execute'; END IF;
END $check$;
SELECT count(*) FROM oly_cell.schema_migrations;
SELECT oly_cell.wall_ms() >= 0;
UPDATE oly_cell.receipts SET result_code = result_code WHERE false;
INSERT INTO oly_cell.receipts SELECT * FROM oly_cell.receipts WHERE false;
""")
            denied = [
                "INSERT INTO oly_cell.schema_migrations(version,candidate) VALUES (999999,'x');",
                "UPDATE oly_cell.partitions SET owner_epoch = owner_epoch WHERE false;",
                "UPDATE oly_cell.identity_issuers SET issuance_enabled = issuance_enabled WHERE false;",
                "INSERT INTO oly_cell.authority_provisions(tenant_id,partition_id,command_id,"
                "digest_version,request_digest) VALUES (decode(repeat('00',16),'hex'),0,"
                "decode(repeat('00',16),'hex'),1,decode(repeat('00',32),'hex'));",
                "INSERT INTO oly_cell.admission_account_commands(tenant_id,partition_id,command_id,"
                "digest_version,request_digest) VALUES (decode(repeat('00',16),'hex'),0,"
                "decode(repeat('00',16),'hex'),1,decode(repeat('00',32),'hex'));",
                "DELETE FROM oly_cell.receipts WHERE false;",
                "TRUNCATE oly_cell.receipts;",
                "ALTER TABLE oly_cell.receipts ADD COLUMN x int;",
                "CREATE TABLE oly_cell.oly_rt_forbidden(a int);",
                "DROP TABLE oly_cell.receipts;",
                "SET session_replication_role = replica;",
            ]
            for statement in denied:
                with self.subTest(statement=statement):
                    rc, _ = r.run_psql(self.psql, self.env,
                                       f"SET ROLE {r.ident(role)};\n{statement}", ok=False)
                    self.assertNotEqual(rc, 0)
        finally:
            r.run_psql(self.psql, self.env,
                f"DROP OWNED BY {r.ident(role)}; DROP ROLE {r.ident(role)};", ok=False)

    def test_existing_privileged_role_is_rejected_without_changes(self):
        role = 'oly_bad_' + uuid.uuid4().hex[:16]
        try:
            r.run_psql(self.psql, self.env,
                       f"CREATE ROLE {r.ident(role)} LOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE "
                       "NOREPLICATION NOBYPASSRLS;")
            with self.assertRaises(r.RoleError):
                r.provision(self.dsn, self.pg_bin, role)
            out = r.run_psql(self.psql, self.env,
                             f"SELECT rolcanlogin::text FROM pg_roles WHERE rolname='{role}';")
            self.assertEqual(out.strip(), 'true')
        finally:
            r.run_psql(self.psql, self.env, f"DROP ROLE IF EXISTS {r.ident(role)};", ok=False)
