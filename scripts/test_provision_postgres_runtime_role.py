"""Run: python -m unittest discover -s scripts -p 'test_provision_postgres_runtime_role.py' -v

Opt-in real role test:
  OLY_RUNTIME_ROLE_DSN=<dedicated loopback PostgreSQL URL>
  OLY_RUNTIME_ROLE_PG_BIN=<absolute PostgreSQL client directory>
Creates temporary NOLOGIN group and LOGIN test roles and drops them in cleanup; no
business rows are changed (runtime checks roll back).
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


def _login_environment(base_env, login):
    """Build a passwordless LOGIN env from the sanitized admin base env."""
    keep = ('PGHOST', 'PGPORT', 'PGDATABASE', 'PGPASSFILE',
            'PGCONNECT_TIMEOUT', 'PGCLIENTENCODING', 'PGOPTIONS')
    env = {k: v for k, v in base_env.items() if not k.upper().startswith('PG')}
    env.update({k: base_env[k] for k in keep if k in base_env})
    env.setdefault('PGPASSFILE', os.devnull)
    env.update(PGUSER=login, PGPASSWORD='')
    return env


def _run_psql_process(psql, env, sql):
    """Same psql invocation as production, returning the process for probes."""
    try:
        return subprocess.run(
            [psql, "-X", "-q", "-A", "-t", "-v", "ON_ERROR_STOP=1",
             "-d", env["PGDATABASE"]],
            env=env, input=sql, capture_output=True, text=True,
            encoding="utf-8", timeout=120)
    except (OSError, subprocess.SubprocessError):
        raise r.RoleError("psql execution failed (external details suppressed)") from None


def _authentication_failed(stderr):
    text = (stderr or '').lower()
    return any(marker in text for marker in (
        'authentication', 'password', 'fe_sendauth', 'pg_hba'))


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
        self.assertIn('version=40', sql)
        self.assertIn("candidate='0040_memory_contexts'", sql)
        self.assertIn('role provisioning requires migration 40', sql)
        self.assertNotIn('requires migration 37', sql)
        self.assertNotIn('requires migration 35', sql)
        self.assertNotIn('requires migration 34', sql)
        self.assertNotIn('requires migration 33', sql)
        self.assertNotIn('requires migration 31', sql)
        self.assertNotIn('requires migration 28', sql)
        self.assertNotIn('requires migration 27', sql)
        self.assertNotIn('requires migration 26', sql)
        self.assertNotIn('requires migration 25', sql)
        self.assertNotIn('requires migration 24', sql)
        self.assertNotIn('requires migration 23', sql)
        self.assertNotIn('migration 22', sql)
        self.assertNotIn('migration 21', sql)
        self.assertNotIn('migration 20', sql)
        self.assertNotIn('migration 19', sql)
        self.assertNotIn('migration 18', sql)
        self.assertIn('migration-40 OLY cell schema', r.__doc__)
        self.assertIn('autonomy run checkpoints stay SELECT/INSERT/UPDATE without', r.__doc__)
        self.assertIn('partition share-lock fence', r.__doc__)
        self.assertIn('Memory retention policy revisions and forget markers are', r.__doc__)
        self.assertIn('world batch receipts and per-session outcome rows are append-only',
                      r.__doc__)
        self.assertIn('neither new batch table receives DELETE', r.__doc__)
        self.assertIn('rebuildable memory projection tables', r.__doc__)
        self.assertIn('memory scope and head rows remain', r.__doc__)
        self.assertIn('F4 budget entries, command receipts, and role policies', r.__doc__)
        self.assertIn('F5 lineage cutpoints and command', r.__doc__)
        self.assertIn('cut pins update only for one-time release', r.__doc__)
        self.assertIn('never receive DELETE', r.__doc__)
        revoke = sql.index('REVOKE DELETE, TRUNCATE, REFERENCES, TRIGGER\n'
                           '  ON ALL TABLES IN SCHEMA oly_cell')
        memory_revoke = sql.index('REVOKE UPDATE ON oly_cell."memory_revisions", '
                                  'oly_cell."memory_overlays", '
                                  'oly_cell."memory_legacy_bindings", '
                                  'oly_cell."memory_commands"')
        budget_revoke = sql.index('oly_cell."budget_entries", '
                                  'oly_cell."budget_commands", '
                                  'oly_cell."budget_roles"')
        timeline_revoke = sql.index('oly_cell."lineage_cutpoints", '
                                    'oly_cell."lineage_commands"')
        owner_grant = sql.index('GRANT DELETE ON oly_cell.world_owners TO "oly_runtime";')
        budget_owner_grant = sql.index(
            'GRANT DELETE ON oly_cell.budget_owners TO "oly_runtime";')
        presence_grant = sql.index('GRANT DELETE ON oly_cell.scene_presence TO "oly_runtime";')
        self.assertLess(revoke, owner_grant)
        self.assertLess(revoke, presence_grant)
        self.assertLess(revoke, memory_revoke)
        self.assertLess(memory_revoke, owner_grant)
        self.assertLess(memory_revoke, budget_revoke)
        self.assertLess(budget_revoke, owner_grant)
        self.assertLess(budget_revoke, timeline_revoke)
        self.assertLess(timeline_revoke, owner_grant)
        self.assertLess(owner_grant, budget_owner_grant)
        self.assertLess(budget_revoke, budget_owner_grant)
        for table in r.MEMORY_DELETE_TABLES:
            grant = sql.index(f'GRANT DELETE ON oly_cell."{table}" TO "oly_runtime";')
            self.assertLess(revoke, grant)
            self.assertLess(memory_revoke, grant)
        self.assertEqual(sql.count('GRANT DELETE'), 8 + len(r.MEMORY_GC_DELETE_TABLES))
        for table in r.MEMORY_APPEND_ONLY_TABLES:
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'GRANT UPDATE ON oly_cell."{table}"', sql)
        self.assertIn('memory_embedding_records', r.MEMORY_APPEND_ONLY_TABLES)
        for table in r.MEMORY_GC_DELETE_TABLES:
            self.assertIn(f'GRANT DELETE ON oly_cell."{table}" TO "oly_runtime";', sql)
            self.assertIn(f'REVOKE UPDATE ON oly_cell."{table}" FROM "oly_runtime";', sql)
            self.assertNotIn(table, r.MEMORY_APPEND_ONLY_TABLES)
            self.assertNotIn(table, r.MEMORY_DELETE_TABLES)
        self.assertNotIn('GRANT DELETE ON oly_cell."memory_shares"', sql)
        self.assertNotIn('oly_cell."memory_shares"', sql)
        for table in r.BUDGET_APPEND_ONLY_TABLES:
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'GRANT UPDATE ON oly_cell."{table}"', sql)
        # Mutable budget authority/head rows keep the default SELECT/INSERT/UPDATE
        # grants and are never named in a destructive or append-only clause.
        for table in ('budget_periods', 'budget_nodes', 'budget_reservations',
                      'budget_role_grants'):
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'oly_cell."{table}"', sql)
        for table in r.TIMELINE_APPEND_ONLY_TABLES:
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'GRANT UPDATE ON oly_cell."{table}"', sql)
        director_revoke = sql.index(
            'oly_cell."director_injections", oly_cell."director_recalls", '
            'oly_cell."director_commands", oly_cell."director_turns", '
            'oly_cell."director_turn_commands", oly_cell."director_cursor_commands", '
            'oly_cell."director_injection_recalls", oly_cell."director_batches", '
            'oly_cell."director_batch_items"')
        self.assertLess(timeline_revoke, director_revoke)
        self.assertLess(director_revoke, owner_grant)
        self.assertIn('director_turns', r.DIRECTOR_APPEND_ONLY_TABLES)
        self.assertIn('director_turn_commands', r.DIRECTOR_APPEND_ONLY_TABLES)
        self.assertIn('director_cursor_commands', r.DIRECTOR_APPEND_ONLY_TABLES)
        self.assertIn('director_injection_recalls', r.DIRECTOR_APPEND_ONLY_TABLES)
        self.assertIn('director_batches', r.DIRECTOR_APPEND_ONLY_TABLES)
        self.assertIn('director_batch_items', r.DIRECTOR_APPEND_ONLY_TABLES)
        for table in r.DIRECTOR_APPEND_ONLY_TABLES:
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'GRANT UPDATE ON oly_cell."{table}"', sql)
        # Mutable director head rows (state and consumption cursor) keep the default
        # SELECT/INSERT/UPDATE grants and are never named in a destructive clause.
        for table in ('director_states', 'director_cursors',
                      'director_memory_translations'):
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'oly_cell."{table}"', sql)
        entitlement_revoke = sql.index('oly_cell."entitlement_commands"')
        self.assertLess(director_revoke, entitlement_revoke)
        self.assertLess(entitlement_revoke, owner_grant)
        for table in r.ENTITLEMENT_APPEND_ONLY_TABLES:
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'GRANT UPDATE ON oly_cell."{table}"', sql)
        for table in ('entitlement_subscriptions', 'entitlement_translations',
                      'entitlement_role_translations'):
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'oly_cell."{table}"', sql)
        scene_revoke = sql.index(
            'oly_cell."scene_message_moderation_events", '
            'oly_cell."scene_message_retention_policies"')
        self.assertLess(entitlement_revoke, scene_revoke)
        self.assertLess(scene_revoke, owner_grant)
        for table in r.SCENE_APPEND_ONLY_TABLES:
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'GRANT UPDATE ON oly_cell."{table}"', sql)
        for table in ('scenes', 'scene_messages', 'scene_participants',
                      'scene_visitor_grants'):
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'oly_cell."{table}"', sql)
        self.assertIn('Scene message', r.__doc__)
        self.assertIn('moderation events and retention policies are append-only', r.__doc__)
        self.assertIn('memory_scope_retention_policies', r.MEMORY_APPEND_ONLY_TABLES)
        self.assertIn('memory_forgets', r.MEMORY_APPEND_ONLY_TABLES)
        self.assertIn('injections, recalls and command receipts are append-only',
                      r.__doc__)
        self.assertIn('all six director tables never receive DELETE', r.__doc__)
        self.assertIn('ledger and tick receipts are append-only as well', r.__doc__)
        self.assertIn('neither new director table ever receives DELETE', r.__doc__)
        self.assertIn('F5+++ consumption cursors stay', r.__doc__)
        self.assertIn('director cursor command receipts and injection', r.__doc__)
        self.assertIn('recalls are append-only as well', r.__doc__)
        self.assertIn('no director\ntable ever receives DELETE', r.__doc__)
        self.assertIn('entitlement command receipts are append-only', r.__doc__)
        self.assertIn('role translation rows stay SELECT/INSERT/UPDATE', r.__doc__)
        # Mutable F5 lineage session/cut-pin rows keep the default
        # SELECT/INSERT/UPDATE grants and are never named in a destructive or
        # append-only clause.
        for table in ('lineage_sessions', 'lineage_cut_pins'):
            self.assertNotIn(f'GRANT DELETE ON oly_cell."{table}"', sql)
            self.assertNotIn(f'oly_cell."{table}"', sql)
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
        self._ensure_migrations()

    def _ensure_migrations(self):
        """Apply only missing additive migrations to the dedicated loopback test DB."""
        schema = Path(__file__).resolve().parents[1] / 'schema'
        rc, out = r.run_psql(
            self.psql, self.env,
            "SELECT version FROM oly_cell.schema_migrations ORDER BY version;", ok=False)
        applied = ({int(line.strip()) for line in out.splitlines() if line.strip()}
                   if rc == 0 else set())
        for path in sorted(schema.glob('[0-9][0-9][0-9][0-9]_*.sql')):
            if int(path.name[:4]) not in applied:
                r.run_psql(self.psql, self.env, path.read_text(encoding='utf-8'))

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
    IF NOT has_table_privilege(current_user, 'oly_cell.worlds', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.worlds', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.worlds', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_owners', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_owners', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_owners', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_owners', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_roles', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_roles', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_roles', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_grants', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_grants', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_grants', 'UPDATE') THEN
        RAISE EXCEPTION 'missing world table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.scenes', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scenes', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scenes', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_participants', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_participants', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_participants', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_presence', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_presence', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_presence', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_presence', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_visitor_grants', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_visitor_grants', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_visitor_grants', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_messages', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_messages', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_messages', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_message_moderation_events', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_message_moderation_events', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_message_retention_policies', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_message_retention_policies', 'INSERT') THEN
        RAISE EXCEPTION 'missing scene table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.memory_scopes', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_scopes', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_scopes', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_heads', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_heads', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_heads', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_revisions', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_revisions', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_overlays', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_overlays', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_legacy_bindings', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_legacy_bindings', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_scope_retention_policies', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_scope_retention_policies', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_forgets', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_forgets', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_docs', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_docs', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_docs', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_docs', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_terms', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_terms', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_terms', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_terms', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_entities', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_entities', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_entities', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_entities', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_predicates', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_predicates', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_predicates', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_predicates', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_index_meta', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_index_meta', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_index_meta', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_index_meta', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_shares', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_shares', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_shares', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_shares', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_embedding_records', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_embedding_records', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.memory_embedding_records', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_embedding_records', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_contexts', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_contexts', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_contexts', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_contexts', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_context_items', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_context_items', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_context_items', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_context_items', 'UPDATE') THEN
        RAISE EXCEPTION 'missing memory table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.budget_periods', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_periods', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_periods', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_nodes', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_nodes', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_nodes', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_reservations', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_reservations', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_reservations', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_role_grants', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_role_grants', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_role_grants', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_entries', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_entries', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_roles', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_roles', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_owners', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_owners', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_owners', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_owners', 'DELETE') THEN
        RAISE EXCEPTION 'missing budget table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.lineage_sessions', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_sessions', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_sessions', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cut_pins', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cut_pins', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cut_pins', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cutpoints', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cutpoints', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_commands', 'INSERT') THEN
        RAISE EXCEPTION 'missing F5 timeline table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.director_states', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_states', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_states', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_injections', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_injections', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_recalls', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_recalls', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_turns', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_turns', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_turn_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_turn_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursors', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursors', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursors', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursor_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursor_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_injection_recalls', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_injection_recalls', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_batches', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_batches', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_batch_items', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_batch_items', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_autonomy_runs', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_autonomy_runs', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_autonomy_runs', 'UPDATE') THEN
        RAISE EXCEPTION 'missing persistent director table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.entitlement_subscriptions', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_subscriptions', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_subscriptions', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_translations', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_translations', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_translations', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_role_translations', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_role_translations', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_role_translations', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_commands', 'INSERT') THEN
        RAISE EXCEPTION 'missing entitlement table DML'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.schema_migrations', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.schema_migrations', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.partitions', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.partitions', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.identity_issuers', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.identity_issuers', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.authority_provisions', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.admission_account_commands', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.admission_backlog_drain_commands', 'INSERT') THEN
        RAISE EXCEPTION 'unexpected admin-table write'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.receipts', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.receipts', 'TRUNCATE') OR
       has_table_privilege(current_user, 'oly_cell.receipts', 'TRIGGER') OR
       has_table_privilege(current_user, 'oly_cell.receipts', 'SELECT WITH GRANT OPTION') OR
       has_table_privilege(current_user, 'oly_cell.worlds', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scenes', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_participants', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_visitor_grants', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_messages', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.world_roles', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.world_grants', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_scopes', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_heads', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_revisions', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_revisions', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_overlays', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_overlays', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_legacy_bindings', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_legacy_bindings', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_scope_retention_policies', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_scope_retention_policies', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_forgets', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_forgets', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_revisions', 'TRUNCATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_heads', 'TRUNCATE') THEN
        RAISE EXCEPTION 'unexpected destructive or grant privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.budget_periods', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_nodes', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_reservations', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_role_grants', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_entries', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.budget_entries', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.budget_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_roles', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.budget_roles', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected budget destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.lineage_sessions', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_cut_pins', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_cutpoints', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_cutpoints', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_commands', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected timeline destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.director_states', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_injections', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_injections', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_recalls', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_recalls', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_turns', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_turns', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_turn_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_turn_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_cursors', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_cursor_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_cursor_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_injection_recalls', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_injection_recalls', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_batches', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_batches', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_batch_items', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_batch_items', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_autonomy_runs', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected director destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.entitlement_subscriptions', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.entitlement_translations', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.entitlement_role_translations', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.entitlement_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.entitlement_commands', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected entitlement destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.scene_message_moderation_events', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.scene_message_moderation_events', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_message_retention_policies', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.scene_message_retention_policies', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_messages', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected scene governance destructive privilege'; END IF;
    IF NOT has_function_privilege(current_user, 'oly_cell.wall_ms()', 'EXECUTE') THEN
        RAISE EXCEPTION 'missing function execute'; END IF;
END $check$;
SELECT count(*) FROM oly_cell.schema_migrations;
SELECT count(*) FROM oly_cell.worlds;
SELECT oly_cell.wall_ms() >= 0;
UPDATE oly_cell.receipts SET result_code = result_code WHERE false;
INSERT INTO oly_cell.receipts SELECT * FROM oly_cell.receipts WHERE false;
UPDATE oly_cell.worlds SET lifecycle = lifecycle WHERE false;
INSERT INTO oly_cell.worlds SELECT * FROM oly_cell.worlds WHERE false;
UPDATE oly_cell.world_owners SET principal_id = principal_id WHERE false;
INSERT INTO oly_cell.world_owners SELECT * FROM oly_cell.world_owners WHERE false;
DELETE FROM oly_cell.world_owners WHERE false;
UPDATE oly_cell.world_roles SET revision = revision WHERE false;
INSERT INTO oly_cell.world_roles SELECT * FROM oly_cell.world_roles WHERE false;
UPDATE oly_cell.world_grants SET extra_permissions = extra_permissions WHERE false;
INSERT INTO oly_cell.world_grants SELECT * FROM oly_cell.world_grants WHERE false;
SELECT count(*) FROM oly_cell.scenes;
SELECT count(*) FROM oly_cell.scene_participants;
SELECT count(*) FROM oly_cell.scene_presence;
SELECT count(*) FROM oly_cell.scene_visitor_grants;
SELECT count(*) FROM oly_cell.scene_messages;
INSERT INTO oly_cell.scenes SELECT * FROM oly_cell.scenes WHERE false;
INSERT INTO oly_cell.scene_participants SELECT * FROM oly_cell.scene_participants WHERE false;
INSERT INTO oly_cell.scene_presence SELECT * FROM oly_cell.scene_presence WHERE false;
INSERT INTO oly_cell.scene_visitor_grants SELECT * FROM oly_cell.scene_visitor_grants WHERE false;
INSERT INTO oly_cell.scene_messages SELECT * FROM oly_cell.scene_messages WHERE false;
SELECT count(*) FROM oly_cell.scene_message_moderation_events;
SELECT count(*) FROM oly_cell.scene_message_retention_policies;
INSERT INTO oly_cell.scene_message_moderation_events SELECT * FROM oly_cell.scene_message_moderation_events WHERE false;
INSERT INTO oly_cell.scene_message_retention_policies SELECT * FROM oly_cell.scene_message_retention_policies WHERE false;
DELETE FROM oly_cell.scene_presence WHERE false;
SELECT count(*) FROM oly_cell.memory_scopes;
SELECT count(*) FROM oly_cell.memory_heads;
SELECT count(*) FROM oly_cell.memory_revisions;
SELECT count(*) FROM oly_cell.memory_overlays;
SELECT count(*) FROM oly_cell.memory_legacy_bindings;
SELECT count(*) FROM oly_cell.memory_commands;
SELECT count(*) FROM oly_cell.memory_scope_retention_policies;
SELECT count(*) FROM oly_cell.memory_forgets;
SELECT count(*) FROM oly_cell.memory_search_docs;
SELECT count(*) FROM oly_cell.memory_search_terms;
SELECT count(*) FROM oly_cell.memory_entities;
SELECT count(*) FROM oly_cell.memory_predicates;
SELECT count(*) FROM oly_cell.memory_index_meta;
UPDATE oly_cell.memory_scopes SET updated_at_ms = updated_at_ms WHERE false;
INSERT INTO oly_cell.memory_scopes SELECT * FROM oly_cell.memory_scopes WHERE false;
UPDATE oly_cell.memory_heads SET updated_at_ms = updated_at_ms WHERE false;
INSERT INTO oly_cell.memory_heads SELECT * FROM oly_cell.memory_heads WHERE false;
INSERT INTO oly_cell.memory_revisions SELECT * FROM oly_cell.memory_revisions WHERE false;
INSERT INTO oly_cell.memory_overlays SELECT * FROM oly_cell.memory_overlays WHERE false;
INSERT INTO oly_cell.memory_legacy_bindings SELECT * FROM oly_cell.memory_legacy_bindings WHERE false;
INSERT INTO oly_cell.memory_commands SELECT * FROM oly_cell.memory_commands WHERE false;
INSERT INTO oly_cell.memory_scope_retention_policies SELECT * FROM oly_cell.memory_scope_retention_policies WHERE false;
INSERT INTO oly_cell.memory_forgets SELECT * FROM oly_cell.memory_forgets WHERE false;
UPDATE oly_cell.memory_search_docs SET updated_at_ms = updated_at_ms WHERE false;
INSERT INTO oly_cell.memory_search_docs SELECT * FROM oly_cell.memory_search_docs WHERE false;
DELETE FROM oly_cell.memory_search_docs WHERE false;
UPDATE oly_cell.memory_search_terms SET tf = tf WHERE false;
INSERT INTO oly_cell.memory_search_terms SELECT * FROM oly_cell.memory_search_terms WHERE false;
DELETE FROM oly_cell.memory_search_terms WHERE false;
UPDATE oly_cell.memory_entities SET role = role WHERE false;
INSERT INTO oly_cell.memory_entities SELECT * FROM oly_cell.memory_entities WHERE false;
DELETE FROM oly_cell.memory_entities WHERE false;
UPDATE oly_cell.memory_predicates SET predicate = predicate WHERE false;
INSERT INTO oly_cell.memory_predicates SELECT * FROM oly_cell.memory_predicates WHERE false;
DELETE FROM oly_cell.memory_predicates WHERE false;
UPDATE oly_cell.memory_index_meta SET watermark = watermark WHERE false;
INSERT INTO oly_cell.memory_index_meta SELECT * FROM oly_cell.memory_index_meta WHERE false;
DELETE FROM oly_cell.memory_index_meta WHERE false;
SELECT count(*) FROM oly_cell.memory_shares;
SELECT count(*) FROM oly_cell.memory_embedding_records;
SELECT count(*) FROM oly_cell.memory_contexts;
SELECT count(*) FROM oly_cell.memory_context_items;
UPDATE oly_cell.memory_shares SET permissions = permissions WHERE false;
INSERT INTO oly_cell.memory_shares SELECT * FROM oly_cell.memory_shares WHERE false;
INSERT INTO oly_cell.memory_embedding_records SELECT * FROM oly_cell.memory_embedding_records WHERE false;
INSERT INTO oly_cell.memory_contexts SELECT * FROM oly_cell.memory_contexts WHERE false;
INSERT INTO oly_cell.memory_context_items SELECT * FROM oly_cell.memory_context_items WHERE false;
DELETE FROM oly_cell.memory_contexts WHERE false;
DELETE FROM oly_cell.memory_context_items WHERE false;
SELECT count(*) FROM oly_cell.budget_periods;
SELECT count(*) FROM oly_cell.budget_nodes;
SELECT count(*) FROM oly_cell.budget_entries;
SELECT count(*) FROM oly_cell.budget_reservations;
SELECT count(*) FROM oly_cell.budget_commands;
SELECT count(*) FROM oly_cell.budget_owners;
SELECT count(*) FROM oly_cell.budget_roles;
SELECT count(*) FROM oly_cell.budget_role_grants;
INSERT INTO oly_cell.budget_periods SELECT * FROM oly_cell.budget_periods WHERE false;
INSERT INTO oly_cell.budget_nodes SELECT * FROM oly_cell.budget_nodes WHERE false;
INSERT INTO oly_cell.budget_entries SELECT * FROM oly_cell.budget_entries WHERE false;
INSERT INTO oly_cell.budget_reservations SELECT * FROM oly_cell.budget_reservations WHERE false;
INSERT INTO oly_cell.budget_commands SELECT * FROM oly_cell.budget_commands WHERE false;
INSERT INTO oly_cell.budget_owners SELECT * FROM oly_cell.budget_owners WHERE false;
INSERT INTO oly_cell.budget_roles SELECT * FROM oly_cell.budget_roles WHERE false;
INSERT INTO oly_cell.budget_role_grants SELECT * FROM oly_cell.budget_role_grants WHERE false;
UPDATE oly_cell.budget_periods SET revision = revision WHERE false;
UPDATE oly_cell.budget_nodes SET revision = revision WHERE false;
UPDATE oly_cell.budget_reservations SET updated_at_ms = updated_at_ms WHERE false;
UPDATE oly_cell.budget_role_grants SET revoked_at_ms = revoked_at_ms WHERE false;
DELETE FROM oly_cell.budget_owners WHERE false;
SELECT count(*) FROM oly_cell.lineage_sessions;
SELECT count(*) FROM oly_cell.lineage_cut_pins;
SELECT count(*) FROM oly_cell.lineage_cutpoints;
SELECT count(*) FROM oly_cell.lineage_commands;
INSERT INTO oly_cell.lineage_sessions SELECT * FROM oly_cell.lineage_sessions WHERE false;
INSERT INTO oly_cell.lineage_cut_pins SELECT * FROM oly_cell.lineage_cut_pins WHERE false;
INSERT INTO oly_cell.lineage_cutpoints SELECT * FROM oly_cell.lineage_cutpoints WHERE false;
INSERT INTO oly_cell.lineage_commands SELECT * FROM oly_cell.lineage_commands WHERE false;
UPDATE oly_cell.lineage_sessions SET updated_at_ms = updated_at_ms WHERE false;
UPDATE oly_cell.lineage_cut_pins SET released_at_ms = released_at_ms WHERE false;
SELECT count(*) FROM oly_cell.director_states;
SELECT count(*) FROM oly_cell.director_injections;
SELECT count(*) FROM oly_cell.director_recalls;
SELECT count(*) FROM oly_cell.director_commands;
SELECT count(*) FROM oly_cell.director_turns;
SELECT count(*) FROM oly_cell.director_turn_commands;
INSERT INTO oly_cell.director_states SELECT * FROM oly_cell.director_states WHERE false;
INSERT INTO oly_cell.director_injections SELECT * FROM oly_cell.director_injections WHERE false;
INSERT INTO oly_cell.director_recalls SELECT * FROM oly_cell.director_recalls WHERE false;
INSERT INTO oly_cell.director_commands SELECT * FROM oly_cell.director_commands WHERE false;
INSERT INTO oly_cell.director_turns SELECT * FROM oly_cell.director_turns WHERE false;
INSERT INTO oly_cell.director_turn_commands SELECT * FROM oly_cell.director_turn_commands WHERE false;
SELECT count(*) FROM oly_cell.director_cursors;
SELECT count(*) FROM oly_cell.director_cursor_commands;
SELECT count(*) FROM oly_cell.director_injection_recalls;
INSERT INTO oly_cell.director_cursors SELECT * FROM oly_cell.director_cursors WHERE false;
INSERT INTO oly_cell.director_cursor_commands SELECT * FROM oly_cell.director_cursor_commands WHERE false;
INSERT INTO oly_cell.director_injection_recalls SELECT * FROM oly_cell.director_injection_recalls WHERE false;
INSERT INTO oly_cell.director_batches SELECT * FROM oly_cell.director_batches WHERE false;
INSERT INTO oly_cell.director_batch_items SELECT * FROM oly_cell.director_batch_items WHERE false;
SELECT count(*) FROM oly_cell.director_batches;
SELECT count(*) FROM oly_cell.director_batch_items;
SELECT count(*) FROM oly_cell.director_autonomy_runs;
INSERT INTO oly_cell.director_autonomy_runs SELECT * FROM oly_cell.director_autonomy_runs WHERE false;
UPDATE oly_cell.director_autonomy_runs SET revision = revision WHERE false;
UPDATE oly_cell.director_states SET revision = revision WHERE false;
UPDATE oly_cell.director_cursors SET revision = revision WHERE false;
SELECT count(*) FROM oly_cell.entitlement_subscriptions;
SELECT count(*) FROM oly_cell.entitlement_translations;
SELECT count(*) FROM oly_cell.entitlement_role_translations;
SELECT count(*) FROM oly_cell.entitlement_commands;
INSERT INTO oly_cell.entitlement_subscriptions SELECT * FROM oly_cell.entitlement_subscriptions WHERE false;
INSERT INTO oly_cell.entitlement_translations SELECT * FROM oly_cell.entitlement_translations WHERE false;
INSERT INTO oly_cell.entitlement_role_translations SELECT * FROM oly_cell.entitlement_role_translations WHERE false;
INSERT INTO oly_cell.entitlement_commands SELECT * FROM oly_cell.entitlement_commands WHERE false;
UPDATE oly_cell.entitlement_subscriptions SET applied_revision = applied_revision WHERE false;
UPDATE oly_cell.entitlement_translations SET status = status WHERE false;
UPDATE oly_cell.entitlement_role_translations SET status = status WHERE false;
SELECT count(*) FROM oly_cell.admission_backlog_drain_commands;
SELECT * FROM oly_cell.partition_share_lock(0);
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
                "INSERT INTO oly_cell.admission_backlog_drain_commands(tenant_id,partition_id,"
                "command_id,digest_version,request_digest,owner_epoch,before_ms,retention_ms,"
                "scan_limit) VALUES (decode(repeat('00',16),'hex'),0,decode(repeat('00',16),'hex'),"
                "1,decode(repeat('00',32),'hex'),1,0,1,1);",
                "DELETE FROM oly_cell.receipts WHERE false;",
                "DELETE FROM oly_cell.worlds WHERE false;",
                "DELETE FROM oly_cell.world_roles WHERE false;",
                "DELETE FROM oly_cell.world_grants WHERE false;",
                "DELETE FROM oly_cell.scenes WHERE false;",
                "DELETE FROM oly_cell.scene_participants WHERE false;",
                "DELETE FROM oly_cell.scene_visitor_grants WHERE false;",
                "DELETE FROM oly_cell.scene_messages WHERE false;",
                "DELETE FROM oly_cell.memory_scopes WHERE false;",
                "DELETE FROM oly_cell.memory_heads WHERE false;",
                "DELETE FROM oly_cell.memory_revisions WHERE false;",
                "UPDATE oly_cell.memory_revisions SET content = content WHERE false;",
                "DELETE FROM oly_cell.memory_overlays WHERE false;",
                "UPDATE oly_cell.memory_overlays SET op = op WHERE false;",
                "DELETE FROM oly_cell.memory_legacy_bindings WHERE false;",
                "UPDATE oly_cell.memory_legacy_bindings SET bound_at_ms = bound_at_ms WHERE false;",
                "DELETE FROM oly_cell.memory_commands WHERE false;",
                "UPDATE oly_cell.memory_commands SET action = action WHERE false;",
                "TRUNCATE oly_cell.memory_commands;",
                "DELETE FROM oly_cell.memory_scope_retention_policies WHERE false;",
                "UPDATE oly_cell.memory_scope_retention_policies SET retention_ms = retention_ms WHERE false;",
                "TRUNCATE oly_cell.memory_scope_retention_policies;",
                "DELETE FROM oly_cell.memory_forgets WHERE false;",
                "DELETE FROM oly_cell.memory_shares WHERE false;",
                "UPDATE oly_cell.memory_embedding_records SET model_id = model_id WHERE false;",
                "DELETE FROM oly_cell.memory_embedding_records WHERE false;",
                "UPDATE oly_cell.memory_contexts SET query_text = query_text WHERE false;",
                "UPDATE oly_cell.memory_context_items SET content = content WHERE false;",
                "TRUNCATE oly_cell.memory_contexts;",
                "UPDATE oly_cell.memory_forgets SET reason = reason WHERE false;",
                "TRUNCATE oly_cell.memory_forgets;",
                "DELETE FROM oly_cell.budget_periods WHERE false;",
                "DELETE FROM oly_cell.budget_nodes WHERE false;",
                "DELETE FROM oly_cell.budget_entries WHERE false;",
                "DELETE FROM oly_cell.budget_reservations WHERE false;",
                "DELETE FROM oly_cell.budget_commands WHERE false;",
                "DELETE FROM oly_cell.budget_roles WHERE false;",
                "DELETE FROM oly_cell.budget_role_grants WHERE false;",
                "UPDATE oly_cell.budget_entries SET entry_id = entry_id WHERE false;",
                "UPDATE oly_cell.budget_commands SET action = action WHERE false;",
                "UPDATE oly_cell.budget_roles SET revision = revision WHERE false;",
                "DELETE FROM oly_cell.lineage_sessions WHERE false;",
                "DELETE FROM oly_cell.lineage_cut_pins WHERE false;",
                "DELETE FROM oly_cell.lineage_cutpoints WHERE false;",
                "DELETE FROM oly_cell.lineage_commands WHERE false;",
                "UPDATE oly_cell.lineage_cutpoints SET cut_seq = cut_seq WHERE false;",
                "UPDATE oly_cell.lineage_commands SET action = action WHERE false;",
                "TRUNCATE oly_cell.lineage_sessions;",
                "TRUNCATE oly_cell.receipts;",
                "DELETE FROM oly_cell.director_states WHERE false;",
                "UPDATE oly_cell.director_injections SET body = body WHERE false;",
                "DELETE FROM oly_cell.director_injections WHERE false;",
                "UPDATE oly_cell.director_recalls SET reason = reason WHERE false;",
                "DELETE FROM oly_cell.director_recalls WHERE false;",
                "UPDATE oly_cell.director_commands SET action = action WHERE false;",
                "DELETE FROM oly_cell.director_commands WHERE false;",
                "UPDATE oly_cell.director_turns SET turns = turns WHERE false;",
                "DELETE FROM oly_cell.director_turns WHERE false;",
                "UPDATE oly_cell.director_turn_commands SET action = action WHERE false;",
                "DELETE FROM oly_cell.director_turn_commands WHERE false;",
                "TRUNCATE oly_cell.director_states;",
                "TRUNCATE oly_cell.director_commands;",
                "TRUNCATE oly_cell.director_turns;",
                "TRUNCATE oly_cell.director_turn_commands;",
                "DELETE FROM oly_cell.director_cursors WHERE false;",
                "UPDATE oly_cell.director_cursor_commands SET turn_seq = turn_seq WHERE false;",
                "DELETE FROM oly_cell.director_cursor_commands WHERE false;",
                "UPDATE oly_cell.director_injection_recalls SET reason = reason WHERE false;",
                "DELETE FROM oly_cell.director_injection_recalls WHERE false;",
                "TRUNCATE oly_cell.director_cursors;",
                "TRUNCATE oly_cell.director_cursor_commands;",
                "TRUNCATE oly_cell.director_injection_recalls;",
                "UPDATE oly_cell.director_batches SET action = action WHERE false;",
                "DELETE FROM oly_cell.director_batches WHERE false;",
                "UPDATE oly_cell.director_batch_items SET revision = revision WHERE false;",
                "DELETE FROM oly_cell.director_batch_items WHERE false;",
                "TRUNCATE oly_cell.director_batches;",
                "TRUNCATE oly_cell.director_batch_items;",
                "DELETE FROM oly_cell.director_autonomy_runs WHERE false;",
                "TRUNCATE oly_cell.director_autonomy_runs;",
                "DELETE FROM oly_cell.entitlement_subscriptions WHERE false;",
                "DELETE FROM oly_cell.entitlement_translations WHERE false;",
                "DELETE FROM oly_cell.entitlement_role_translations WHERE false;",
                "UPDATE oly_cell.entitlement_commands SET action = action WHERE false;",
                "DELETE FROM oly_cell.entitlement_commands WHERE false;",
                "TRUNCATE oly_cell.entitlement_subscriptions;",
                "TRUNCATE oly_cell.entitlement_role_translations;",
                "TRUNCATE oly_cell.entitlement_commands;",
                "DELETE FROM oly_cell.scene_message_moderation_events WHERE false;",
                "UPDATE oly_cell.scene_message_moderation_events SET action = action WHERE false;",
                "DELETE FROM oly_cell.scene_message_retention_policies WHERE false;",
                "UPDATE oly_cell.scene_message_retention_policies SET retention_ms = retention_ms WHERE false;",
                "TRUNCATE oly_cell.scene_message_moderation_events;",
                "TRUNCATE oly_cell.scene_message_retention_policies;",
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
            # A runtime DELETE on world_owners is allowed but the guard trigger
            # still rejects removing the last owner. Fixture writes roll back.
            world_guard_probe = f"""
BEGIN;
DO $world_fixture$
DECLARE
    n integer;
    t oly_cell.id16;
    w oly_cell.id16;
    part integer;
    p1 oly_cell.id16 := decode(repeat('41',16),'hex');
    p2 oly_cell.id16 := decode(repeat('42',16),'hex');
BEGIN
    FOR n IN 1..1000 LOOP
        t := decode(md5('oly_rt_world_t_' || n || ':' || random()::text), 'hex');
        w := decode(md5('oly_rt_world_w_' || n || ':' || random()::text), 'hex');
        part := oly_cell.partition_v1(t, w);
        EXIT WHEN NOT EXISTS (SELECT 1 FROM oly_cell.partitions WHERE partition_id = part);
    END LOOP;
    IF EXISTS (SELECT 1 FROM oly_cell.partitions WHERE partition_id = part) THEN
        RAISE EXCEPTION 'no free partition for world guard probe';
    END IF;
    INSERT INTO oly_cell.partitions(partition_id, cell_id, owner_epoch, phase)
        VALUES (part, t, 1, 'active');
    INSERT INTO oly_cell.stream_heads(tenant_id, stream_id, partition_id)
        VALUES (t, w, part);
    INSERT INTO oly_cell.worlds(tenant_id, world_id, partition_id, canon,
        canon_digest, created_at_ms, created_by)
        VALUES (t, w, part, decode('00ff80','hex'), sha256(decode('00ff80','hex')),
                oly_cell.wall_ms(), p1);
    INSERT INTO oly_cell.world_owners(tenant_id, world_id, principal_id, granted_by,
        created_at_ms)
        VALUES (t, w, p1, p1, oly_cell.wall_ms()),
               (t, w, p2, p1, oly_cell.wall_ms());
    PERFORM set_config('oly_rt_probe.tenant', encode(t,'hex'), true);
    PERFORM set_config('oly_rt_probe.world', encode(w,'hex'), true);
    PERFORM set_config('oly_rt_probe.owner1', encode(p1,'hex'), true);
    PERFORM set_config('oly_rt_probe.owner2', encode(p2,'hex'), true);
END $world_fixture$;
SET LOCAL ROLE {r.ident(role)};
DO $world_guard$
DECLARE
    t oly_cell.id16 := decode(current_setting('oly_rt_probe.tenant'),'hex');
    w oly_cell.id16 := decode(current_setting('oly_rt_probe.world'),'hex');
    p1 oly_cell.id16 := decode(current_setting('oly_rt_probe.owner1'),'hex');
    p2 oly_cell.id16 := decode(current_setting('oly_rt_probe.owner2'),'hex');
    affected bigint;
    state text;
    message text;
BEGIN
    DELETE FROM oly_cell.world_owners
     WHERE tenant_id = t AND world_id = w AND principal_id = p2;
    GET DIAGNOSTICS affected = ROW_COUNT;
    IF affected <> 1 THEN
        RAISE EXCEPTION 'world_owners delete probe affected % rows', affected;
    END IF;
    BEGIN
        DELETE FROM oly_cell.world_owners
         WHERE tenant_id = t AND world_id = w AND principal_id = p1;
    EXCEPTION WHEN OTHERS THEN
        GET STACKED DIAGNOSTICS state = RETURNED_SQLSTATE, message = MESSAGE_TEXT;
    END;
    IF state IS DISTINCT FROM 'P0001' OR message IS DISTINCT FROM 'world.last_owner' THEN
        RAISE EXCEPTION 'world last-owner guard probe failed: % / %', state, message;
    END IF;
END $world_guard$;
ROLLBACK;
"""
            r.run_psql(self.psql, self.env, world_guard_probe)
        finally:
            r.run_psql(self.psql, self.env,
                f"DROP OWNED BY {r.ident(role)}; DROP ROLE {r.ident(role)};", ok=False)

    def test_login_role_inherits_group_grants_are_real(self):
        token = uuid.uuid4().hex[:16]
        group = 'oly_rt_' + token
        login = 'oly_rt_login_' + token
        try:
            first = r.provision(self.dsn, self.pg_bin, group)
            self.assertEqual(first['role'], group)
            r.run_psql(
                self.psql, self.env,
                f"CREATE ROLE {r.ident(login)} LOGIN NOSUPERUSER NOCREATEDB "
                "NOCREATEROLE NOREPLICATION NOBYPASSRLS;\n"
                f"GRANT {r.ident(group)} TO {r.ident(login)};")
            login_env = _login_environment(self.env, login)
            probe = _run_psql_process(self.psql, login_env, "SELECT current_user;")
            if probe.returncode:
                if _authentication_failed(probe.stderr):
                    self.skipTest('temporary LOGIN role requires non-trust '
                                  'authentication; skipping real inheritance test')
                self.fail(f"LOGIN role connection failed (exit {probe.returncode}; "
                          "external details suppressed)")
            self.assertEqual(probe.stdout.strip(), login)

            attrs = r.run_psql(
                self.psql, login_env,
                "SELECT rolcanlogin::text || '|' || rolinherit::text || '|' || "
                "rolsuper::text || '|' || rolcreatedb::text || '|' || "
                "rolcreaterole::text || '|' || rolreplication::text || '|' || "
                "rolbypassrls::text FROM pg_roles WHERE rolname = current_user;")
            self.assertEqual(attrs.strip(), 'true|true|false|false|false|false|false')

            r.run_psql(self.psql, login_env, f"""
DO $login_grants$
BEGIN
    IF current_user <> {login!r} THEN
        RAISE EXCEPTION 'unexpected current_user'; END IF;
    IF NOT has_schema_privilege(current_user, 'oly_cell', 'USAGE') THEN
        RAISE EXCEPTION 'missing inherited schema usage'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.receipts', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.receipts', 'UPDATE') THEN
        RAISE EXCEPTION 'missing inherited receipts DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.worlds', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_owners', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_roles', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_grants', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.world_owners', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scenes', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scenes', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scenes', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_participants', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_participants', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_participants', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_presence', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_presence', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_presence', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_presence', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_visitor_grants', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_visitor_grants', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_visitor_grants', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_messages', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_messages', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_messages', 'UPDATE') THEN
        RAISE EXCEPTION 'missing inherited world/scene table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.scene_message_moderation_events', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_message_moderation_events', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_message_retention_policies', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.scene_message_retention_policies', 'INSERT') THEN
        RAISE EXCEPTION 'missing inherited scene governance table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.memory_scopes', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_scopes', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_scopes', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_heads', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_heads', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_heads', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_revisions', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_revisions', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_overlays', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_overlays', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_legacy_bindings', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_legacy_bindings', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_scope_retention_policies', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_scope_retention_policies', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_forgets', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_forgets', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_docs', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_docs', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_docs', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_docs', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_terms', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_terms', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_terms', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_search_terms', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_entities', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_entities', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_entities', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_entities', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_predicates', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_predicates', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_predicates', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_predicates', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_index_meta', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_index_meta', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_index_meta', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_index_meta', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_shares', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_shares', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_shares', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_shares', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_embedding_records', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_embedding_records', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.memory_embedding_records', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_embedding_records', 'DELETE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_contexts', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_contexts', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_contexts', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_contexts', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_context_items', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_context_items', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.memory_context_items', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_context_items', 'UPDATE') THEN
        RAISE EXCEPTION 'missing inherited memory table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.budget_periods', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_periods', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_periods', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_nodes', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_nodes', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_nodes', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_reservations', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_reservations', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_reservations', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_role_grants', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_role_grants', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_role_grants', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_entries', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_entries', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_roles', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_roles', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_owners', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_owners', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_owners', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.budget_owners', 'DELETE') THEN
        RAISE EXCEPTION 'missing inherited budget table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.lineage_sessions', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_sessions', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_sessions', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cut_pins', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cut_pins', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cut_pins', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cutpoints', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_cutpoints', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.lineage_commands', 'INSERT') THEN
        RAISE EXCEPTION 'missing inherited F5 timeline table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.director_states', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_states', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_states', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_injections', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_injections', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_recalls', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_recalls', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_turns', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_turns', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_turn_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_turn_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursors', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursors', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursors', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursor_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_cursor_commands', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_injection_recalls', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_injection_recalls', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_batches', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_batches', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_batch_items', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.director_batch_items', 'INSERT') THEN
        RAISE EXCEPTION 'missing inherited persistent director table DML'; END IF;
    IF NOT has_table_privilege(current_user, 'oly_cell.entitlement_subscriptions', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_subscriptions', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_subscriptions', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_translations', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_translations', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_translations', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_role_translations', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_role_translations', 'INSERT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_role_translations', 'UPDATE') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_commands', 'SELECT') OR
       NOT has_table_privilege(current_user, 'oly_cell.entitlement_commands', 'INSERT') THEN
        RAISE EXCEPTION 'missing inherited entitlement table DML'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.worlds', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scenes', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_participants', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_visitor_grants', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_messages', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.world_roles', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.world_grants', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_scopes', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_heads', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_revisions', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_revisions', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_overlays', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_overlays', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_legacy_bindings', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_legacy_bindings', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.memory_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.memory_commands', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected inherited world/scene/memory delete'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.budget_periods', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_nodes', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_reservations', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_role_grants', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_entries', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.budget_entries', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.budget_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.budget_roles', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.budget_roles', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected inherited budget destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.lineage_sessions', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_cut_pins', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_cutpoints', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_cutpoints', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.lineage_commands', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected inherited timeline destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.director_states', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_injections', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_injections', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_recalls', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_recalls', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_turns', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_turns', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_turn_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_turn_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_cursors', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_cursor_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_cursor_commands', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_injection_recalls', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_injection_recalls', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_batches', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_batches', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.director_batch_items', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.director_batch_items', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected inherited director destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.entitlement_subscriptions', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.entitlement_translations', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.entitlement_role_translations', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.entitlement_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.entitlement_commands', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected inherited entitlement destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.scene_message_moderation_events', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.scene_message_moderation_events', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_message_retention_policies', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.scene_message_retention_policies', 'DELETE') OR
       has_table_privilege(current_user, 'oly_cell.scene_messages', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected inherited scene governance destructive privilege'; END IF;
    IF has_table_privilege(current_user, 'oly_cell.schema_migrations', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.admission_backlog_drain_commands', 'INSERT') OR
       has_table_privilege(current_user, 'oly_cell.admission_backlog_drain_commands', 'UPDATE') OR
       has_table_privilege(current_user, 'oly_cell.admission_backlog_drain_commands', 'DELETE') THEN
        RAISE EXCEPTION 'unexpected schema_migrations or drain ledger write'; END IF;
    IF has_schema_privilege(current_user, 'oly_cell', 'CREATE') THEN
        RAISE EXCEPTION 'unexpected schema create'; END IF;
    IF NOT has_function_privilege(current_user, 'oly_cell.wall_ms()', 'EXECUTE') THEN
        RAISE EXCEPTION 'missing inherited wall_ms execute'; END IF;
END $login_grants$;
""")
            has_accounts = r.run_psql(
                self.psql, login_env,
                "SELECT EXISTS (SELECT 1 FROM oly_cell.admission_accounts)::text;"
            ).strip()
            self.assertIn(has_accounts, ('true', 'false'))
            runtime = [
                "UPDATE oly_cell.receipts SET reconciliation_pending = "
                "reconciliation_pending WHERE false;",
                "INSERT INTO oly_cell.receipts SELECT * FROM oly_cell.receipts "
                "WHERE false;",
                "DELETE FROM oly_cell.world_owners WHERE false;",
                "DELETE FROM oly_cell.scene_presence WHERE false;",
                "UPDATE oly_cell.memory_scopes SET updated_at_ms = updated_at_ms WHERE false;",
                "INSERT INTO oly_cell.memory_scopes SELECT * FROM oly_cell.memory_scopes "
                "WHERE false;",
                "UPDATE oly_cell.memory_heads SET updated_at_ms = updated_at_ms WHERE false;",
                "INSERT INTO oly_cell.memory_revisions SELECT * FROM oly_cell.memory_revisions "
                "WHERE false;",
                "UPDATE oly_cell.memory_search_docs SET updated_at_ms = updated_at_ms "
                "WHERE false;",
                "INSERT INTO oly_cell.memory_index_meta SELECT * FROM oly_cell.memory_index_meta "
                "WHERE false;",
                "DELETE FROM oly_cell.memory_search_docs WHERE false;",
                "DELETE FROM oly_cell.memory_search_terms WHERE false;",
                "DELETE FROM oly_cell.memory_entities WHERE false;",
                "DELETE FROM oly_cell.memory_predicates WHERE false;",
                "DELETE FROM oly_cell.memory_index_meta WHERE false;",
                "SELECT count(*) FROM oly_cell.memory_shares;",
                "SELECT count(*) FROM oly_cell.memory_embedding_records;",
                "SELECT count(*) FROM oly_cell.memory_contexts;",
                "SELECT count(*) FROM oly_cell.memory_context_items;",
                "UPDATE oly_cell.memory_shares SET permissions = permissions WHERE false;",
                "INSERT INTO oly_cell.memory_shares SELECT * FROM oly_cell.memory_shares WHERE false;",
                "INSERT INTO oly_cell.memory_embedding_records SELECT * FROM oly_cell.memory_embedding_records WHERE false;",
                "INSERT INTO oly_cell.memory_contexts SELECT * FROM oly_cell.memory_contexts WHERE false;",
                "INSERT INTO oly_cell.memory_context_items SELECT * FROM oly_cell.memory_context_items WHERE false;",
                "DELETE FROM oly_cell.memory_contexts WHERE false;",
                "DELETE FROM oly_cell.memory_context_items WHERE false;",
                "UPDATE oly_cell.budget_periods SET revision = revision WHERE false;",
                "UPDATE oly_cell.budget_nodes SET revision = revision WHERE false;",
                "UPDATE oly_cell.budget_reservations SET updated_at_ms = updated_at_ms "
                "WHERE false;",
                "UPDATE oly_cell.budget_role_grants SET revoked_at_ms = revoked_at_ms "
                "WHERE false;",
                "INSERT INTO oly_cell.budget_entries SELECT * FROM oly_cell.budget_entries "
                "WHERE false;",
                "INSERT INTO oly_cell.budget_commands SELECT * FROM oly_cell.budget_commands "
                "WHERE false;",
                "INSERT INTO oly_cell.budget_roles SELECT * FROM oly_cell.budget_roles "
                "WHERE false;",
                "DELETE FROM oly_cell.budget_owners WHERE false;",
                "INSERT INTO oly_cell.lineage_sessions SELECT * FROM "
                "oly_cell.lineage_sessions WHERE false;",
                "INSERT INTO oly_cell.lineage_cut_pins SELECT * FROM "
                "oly_cell.lineage_cut_pins WHERE false;",
                "INSERT INTO oly_cell.lineage_cutpoints SELECT * FROM "
                "oly_cell.lineage_cutpoints WHERE false;",
                "INSERT INTO oly_cell.lineage_commands SELECT * FROM "
                "oly_cell.lineage_commands WHERE false;",
                "UPDATE oly_cell.lineage_sessions SET updated_at_ms = updated_at_ms "
                "WHERE false;",
                "UPDATE oly_cell.lineage_cut_pins SET released_at_ms = released_at_ms "
                "WHERE false;",
                "INSERT INTO oly_cell.director_states SELECT * FROM "
                "oly_cell.director_states WHERE false;",
                "UPDATE oly_cell.director_states SET revision = revision WHERE false;",
                "INSERT INTO oly_cell.director_injections SELECT * FROM "
                "oly_cell.director_injections WHERE false;",
                "INSERT INTO oly_cell.director_recalls SELECT * FROM "
                "oly_cell.director_recalls WHERE false;",
                "INSERT INTO oly_cell.director_commands SELECT * FROM "
                "oly_cell.director_commands WHERE false;",
                "INSERT INTO oly_cell.director_turns SELECT * FROM "
                "oly_cell.director_turns WHERE false;",
                "INSERT INTO oly_cell.director_turn_commands SELECT * FROM "
                "oly_cell.director_turn_commands WHERE false;",
                "INSERT INTO oly_cell.director_cursors SELECT * FROM "
                "oly_cell.director_cursors WHERE false;",
                "UPDATE oly_cell.director_cursors SET revision = revision WHERE false;",
                "INSERT INTO oly_cell.director_cursor_commands SELECT * FROM "
                "oly_cell.director_cursor_commands WHERE false;",
                "INSERT INTO oly_cell.director_injection_recalls SELECT * FROM "
                "oly_cell.director_injection_recalls WHERE false;",
                "INSERT INTO oly_cell.director_batches SELECT * FROM "
                "oly_cell.director_batches WHERE false;",
                "INSERT INTO oly_cell.director_batch_items SELECT * FROM "
                "oly_cell.director_batch_items WHERE false;",
                "INSERT INTO oly_cell.director_autonomy_runs SELECT * FROM "
                "oly_cell.director_autonomy_runs WHERE false;",
                "UPDATE oly_cell.director_autonomy_runs SET revision = revision WHERE false;",
                "INSERT INTO oly_cell.entitlement_subscriptions SELECT * FROM "
                "oly_cell.entitlement_subscriptions WHERE false;",
                "UPDATE oly_cell.entitlement_subscriptions SET applied_revision = "
                "applied_revision WHERE false;",
                "INSERT INTO oly_cell.entitlement_translations SELECT * FROM "
                "oly_cell.entitlement_translations WHERE false;",
                "UPDATE oly_cell.entitlement_translations SET status = status "
                "WHERE false;",
                "INSERT INTO oly_cell.entitlement_role_translations SELECT * FROM "
                "oly_cell.entitlement_role_translations WHERE false;",
                "UPDATE oly_cell.entitlement_role_translations SET status = status "
                "WHERE false;",
                "INSERT INTO oly_cell.entitlement_commands SELECT * FROM "
                "oly_cell.entitlement_commands WHERE false;",
                "INSERT INTO oly_cell.scene_message_moderation_events SELECT * FROM "
                "oly_cell.scene_message_moderation_events WHERE false;",
                "INSERT INTO oly_cell.scene_message_retention_policies SELECT * FROM "
                "oly_cell.scene_message_retention_policies WHERE false;",
            ]
            if has_accounts == 'true':
                # Exercise a real row's trigger only when the table is non-empty.
                runtime.append(
                    "UPDATE oly_cell.admission_accounts SET retired = retired WHERE "
                    "ctid = (SELECT ctid FROM oly_cell.admission_accounts LIMIT 1);")
            r.run_psql(self.psql, login_env,
                       "BEGIN;\n" + "\n".join(runtime) + "\nROLLBACK;")

            denied = [
                "DELETE FROM oly_cell.memory_shares WHERE false;",
                "UPDATE oly_cell.memory_embedding_records SET model_id = model_id WHERE false;",
                "DELETE FROM oly_cell.memory_embedding_records WHERE false;",
                "UPDATE oly_cell.memory_contexts SET query_text = query_text WHERE false;",
                "UPDATE oly_cell.memory_context_items SET content = content WHERE false;",
                "TRUNCATE oly_cell.memory_contexts;",
                "INSERT INTO oly_cell.schema_migrations(version, candidate) "
                "VALUES (999999, 'x');",
                "DELETE FROM oly_cell.receipts WHERE false;",
                "DELETE FROM oly_cell.worlds WHERE false;",
                "DELETE FROM oly_cell.world_grants WHERE false;",
                "DELETE FROM oly_cell.scenes WHERE false;",
                "DELETE FROM oly_cell.scene_participants WHERE false;",
                "DELETE FROM oly_cell.scene_visitor_grants WHERE false;",
                "DELETE FROM oly_cell.scene_messages WHERE false;",
                "DELETE FROM oly_cell.memory_scopes WHERE false;",
                "DELETE FROM oly_cell.memory_heads WHERE false;",
                "DELETE FROM oly_cell.memory_revisions WHERE false;",
                "UPDATE oly_cell.memory_revisions SET content = content WHERE false;",
                "DELETE FROM oly_cell.memory_overlays WHERE false;",
                "DELETE FROM oly_cell.memory_legacy_bindings WHERE false;",
                "DELETE FROM oly_cell.memory_commands WHERE false;",
                "UPDATE oly_cell.memory_commands SET action = action WHERE false;",
                "DELETE FROM oly_cell.budget_periods WHERE false;",
                "DELETE FROM oly_cell.budget_nodes WHERE false;",
                "DELETE FROM oly_cell.budget_entries WHERE false;",
                "DELETE FROM oly_cell.budget_reservations WHERE false;",
                "DELETE FROM oly_cell.budget_commands WHERE false;",
                "DELETE FROM oly_cell.budget_roles WHERE false;",
                "DELETE FROM oly_cell.budget_role_grants WHERE false;",
                "UPDATE oly_cell.budget_entries SET entry_id = entry_id WHERE false;",
                "UPDATE oly_cell.budget_commands SET action = action WHERE false;",
                "UPDATE oly_cell.budget_roles SET revision = revision WHERE false;",
                "DELETE FROM oly_cell.lineage_sessions WHERE false;",
                "DELETE FROM oly_cell.lineage_cut_pins WHERE false;",
                "DELETE FROM oly_cell.lineage_cutpoints WHERE false;",
                "DELETE FROM oly_cell.lineage_commands WHERE false;",
                "UPDATE oly_cell.lineage_cutpoints SET cut_seq = cut_seq WHERE false;",
                "UPDATE oly_cell.lineage_commands SET action = action WHERE false;",
                "TRUNCATE oly_cell.lineage_cutpoints;",
                "DELETE FROM oly_cell.director_states WHERE false;",
                "UPDATE oly_cell.director_injections SET body = body WHERE false;",
                "DELETE FROM oly_cell.director_injections WHERE false;",
                "UPDATE oly_cell.director_recalls SET reason = reason WHERE false;",
                "DELETE FROM oly_cell.director_recalls WHERE false;",
                "UPDATE oly_cell.director_commands SET action = action WHERE false;",
                "DELETE FROM oly_cell.director_commands WHERE false;",
                "UPDATE oly_cell.director_turns SET turns = turns WHERE false;",
                "DELETE FROM oly_cell.director_turns WHERE false;",
                "UPDATE oly_cell.director_turn_commands SET action = action WHERE false;",
                "DELETE FROM oly_cell.director_turn_commands WHERE false;",
                "TRUNCATE oly_cell.director_commands;",
                "TRUNCATE oly_cell.director_turns;",
                "TRUNCATE oly_cell.director_turn_commands;",
                "DELETE FROM oly_cell.director_cursors WHERE false;",
                "UPDATE oly_cell.director_cursor_commands SET turn_seq = turn_seq WHERE false;",
                "DELETE FROM oly_cell.director_cursor_commands WHERE false;",
                "UPDATE oly_cell.director_injection_recalls SET reason = reason WHERE false;",
                "DELETE FROM oly_cell.director_injection_recalls WHERE false;",
                "TRUNCATE oly_cell.director_cursors;",
                "TRUNCATE oly_cell.director_cursor_commands;",
                "TRUNCATE oly_cell.director_injection_recalls;",
                "UPDATE oly_cell.director_batches SET action = action WHERE false;",
                "DELETE FROM oly_cell.director_batches WHERE false;",
                "UPDATE oly_cell.director_batch_items SET revision = revision WHERE false;",
                "DELETE FROM oly_cell.director_batch_items WHERE false;",
                "TRUNCATE oly_cell.director_batches;",
                "TRUNCATE oly_cell.director_batch_items;",
                "DELETE FROM oly_cell.director_autonomy_runs WHERE false;",
                "TRUNCATE oly_cell.director_autonomy_runs;",
                "DELETE FROM oly_cell.entitlement_subscriptions WHERE false;",
                "DELETE FROM oly_cell.entitlement_translations WHERE false;",
                "DELETE FROM oly_cell.entitlement_role_translations WHERE false;",
                "UPDATE oly_cell.entitlement_commands SET action = action WHERE false;",
                "DELETE FROM oly_cell.entitlement_commands WHERE false;",
                "TRUNCATE oly_cell.entitlement_subscriptions;",
                "TRUNCATE oly_cell.entitlement_role_translations;",
                "TRUNCATE oly_cell.entitlement_commands;",
                "DELETE FROM oly_cell.scene_message_moderation_events WHERE false;",
                "UPDATE oly_cell.scene_message_moderation_events SET action = action WHERE false;",
                "DELETE FROM oly_cell.scene_message_retention_policies WHERE false;",
                "UPDATE oly_cell.scene_message_retention_policies SET retention_ms = retention_ms WHERE false;",
                "TRUNCATE oly_cell.scene_message_moderation_events;",
                "TRUNCATE oly_cell.scene_message_retention_policies;",
                "CREATE TABLE oly_cell.oly_rt_login_forbidden(a int);",
            ]
            for statement in denied:
                with self.subTest(statement=statement):
                    rc, _ = r.run_psql(
                        self.psql, login_env,
                        f"BEGIN;\n{statement}\nROLLBACK;", ok=False)
                    self.assertNotEqual(
                        rc, 0, "LOGIN role unexpectedly executed: " + statement)
        finally:
            for statement in (
                f"DROP OWNED BY {r.ident(login)};",
                f"REVOKE {r.ident(group)} FROM {r.ident(login)};",
                f"DROP OWNED BY {r.ident(group)};",
                f"DROP ROLE IF EXISTS {r.ident(login)};",
                f"DROP ROLE IF EXISTS {r.ident(group)};",
            ):
                try:
                    r.run_psql(self.psql, self.env, statement, ok=False)
                except Exception:
                    pass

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
