#!/usr/bin/env python3
"""Local PostgreSQL logical backup drill (stdlib only, PostgreSQL 17+).

Example (DSN is read from the environment, never passed to child argv):
  python scripts/verify_postgres_logical_backup.py --dsn-env OLY_N4_DSN \
    --source-db oly_continuous_test --pg-bin "C:/Program Files/PostgreSQL/18/bin"

Only explicit numeric loopback / dedicated *_test or oly_n4_fixture_* sources
are accepted. Source transactions are READ ONLY. Every restore uses CREATE
DATABASE with a fresh UUID, never --clean, DROP, or an existing database.
Created databases are retained, including failures, for explicit operator cleanup.
The custom archive is temporary and removed on exit; report contains hashes and
counts, never rows or connection credentials. Run with source writers/DDL stopped:
MVCC does not snapshot sequence state. This is a logical integrity drill, not HA,
PITR, an encrypted backup repository, or recovery of external keyring material.
Database ownership, SQL role grants and cluster-global objects are out of scope.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import uuid
from urllib.parse import unquote, urlsplit

REQUIRED = {'schema_migrations', 'partitions', 'identity_issuers', 'stream_heads',
            'facts', 'acl', 'receipts', 'inbox', 'admission_accounts',
            'admission_account_commands', 'quota_accounts', 'charge_reservations',
            'tasks', 'task_attempts', 'outbox',
            'worlds', 'world_owners', 'world_roles', 'world_grants',
    'scenes', 'scene_participants', 'scene_presence', 'scene_visitor_grants',
    'scene_messages', 'scene_message_moderation_events',
    'scene_message_retention_policies',
    'memory_scopes', 'memory_revisions', 'memory_overlays', 'memory_heads',
    'memory_legacy_bindings', 'memory_commands',
    'memory_scope_retention_policies', 'memory_forgets',
    'memory_search_docs', 'memory_search_terms', 'memory_entities',
    'memory_predicates', 'memory_index_meta', 'memory_shares',
    'memory_embedding_records', 'memory_contexts', 'memory_context_items',
    'budget_periods', 'budget_nodes', 'budget_entries', 'budget_reservations',
    'budget_commands', 'budget_owners', 'budget_roles', 'budget_role_grants',
    'lineage_sessions', 'lineage_cut_pins', 'lineage_cutpoints',
    'lineage_commands',
    'director_states', 'director_injections', 'director_recalls',
    'director_commands', 'director_turns', 'director_turn_commands',
    'director_cursors', 'director_cursor_commands', 'director_injection_recalls',
    'director_memory_translations',
    'director_batches', 'director_batch_items', 'director_autonomy_runs',
    'entitlement_subscriptions', 'entitlement_translations',
    'entitlement_role_translations', 'entitlement_commands',
    'admission_backlog_drain_commands'}
BOUNDARY = 'logical_backup_restore_only; no HA/PITR/external keyring/role grants'


class DrillError(Exception):
    pass


def ident(value):
    return '"' + value.replace('"', '""') + '"'


def literal(value):
    return "'" + value.replace("'", "''") + "'"


def connection(dsn, expected):
    """Strict URL grammar prevents libpq service/hostaddr/options overrides."""
    try:
        u = urlsplit(dsn)
        database = unquote(u.path[1:])
        port = u.port
        if (u.scheme not in ('postgres', 'postgresql') or
                u.hostname not in ('127.0.0.1', '::1') or not port or
                u.query or u.fragment or database != expected or
                not re.fullmatch(r'[a-z][a-z0-9_]{0,62}', database) or
                not (database.endswith('_test') or
                     re.fullmatch(r'oly_n4_fixture_[0-9a-f]{32}', database)) or
                not u.username):
            raise ValueError()
        values = dict(PGHOST=u.hostname, PGPORT=str(port), PGDATABASE=database,
                      PGUSER=unquote(u.username), PGPASSWORD=unquote(u.password or ''))
        if any('\x00' in v or '\n' in v or '\r' in v for v in values.values()):
            raise ValueError()
        return values
    except (ValueError, TypeError):
        raise DrillError('invalid explicit loopback dedicated-test DSN') from None


def environment(conn, database=None):
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith('PG')}
    # Do not forward the DSN environment variable (or other PostgreSQL URLs).
    env = {k: v for k, v in env.items()
           if 'postgresql://' not in v and 'postgres://' not in v}
    env.update(conn)
    if database:
        env['PGDATABASE'] = database
    env.update(PGCONNECT_TIMEOUT='5', PGCLIENTENCODING='UTF8',
               PGOPTIONS='-c statement_timeout=120000 -c lock_timeout=5000 '
                         '-c timezone=UTC -c datestyle=ISO -c bytea_output=hex',
               PGPASSFILE=os.devnull)
    return env


class Tools:
    def __init__(self, directory):
        root = Path(directory)
        if not root.is_absolute():
            raise DrillError('--pg-bin must be an explicit absolute directory')
        self.paths = {}
        self.versions = {}
        for name in ('psql', 'pg_dump', 'pg_restore'):
            path = root / (name + ('.exe' if os.name == 'nt' else ''))
            if not path.is_file():
                raise DrillError('missing PostgreSQL executable: ' + name)
            self.paths[name] = str(path.resolve())
            version = self.run(name, ['--version'], None).strip()
            match = re.search(r'PostgreSQL\) (\d+)(?:\.\d+)*', version)
            if not match or int(match[1]) < 17:
                raise DrillError('PostgreSQL client version must be 17+')
            self.versions[name] = version
        if len({re.search(r'PostgreSQL\) (\d+)', v)[1]
                for v in self.versions.values()}) != 1:
            raise DrillError('PostgreSQL client major versions differ')

    def run(self, name, args, env, sql=None):
        try:
            p = subprocess.run([self.paths[name], *args], env=env, input=sql,
                               capture_output=True, text=True, encoding='utf-8',
                               timeout=180)
        except (OSError, subprocess.SubprocessError):
            raise DrillError(name + ' execution failed (external details suppressed)') from None
        if p.returncode:
            # stderr may echo connection strings, SQL data, or credentials.
            raise DrillError(f'{name} failed (exit {p.returncode}; external details suppressed)')
        return p.stdout

    def sql(self, env, sql):
        return self.run('psql', ['-X', '-qAt', '-w', '-v', 'ON_ERROR_STOP=1'], env, sql)


class Snapshot:
    """One read-only transaction; stdout markers keep the exported snapshot alive."""
    def __init__(self, tools, env):
        self.process = subprocess.Popen(
            [tools.paths['psql'], '-X', '-qAt', '-w', '-v', 'ON_ERROR_STOP=1'],
            env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL, text=True, encoding='utf-8', bufsize=1)
        self.query('BEGIN ISOLATION LEVEL REPEATABLE READ READ ONLY;')
        self.snapshot = self.query('SELECT pg_export_snapshot();')[0]

    def query(self, sql):
        marker = 'n4_' + uuid.uuid4().hex
        try:
            self.process.stdin.write(sql + '\n\\echo ' + marker + '\n')
            self.process.stdin.flush()
            rows = []
            for line in self.process.stdout:
                value = line.rstrip('\r\n')
                if value == marker:
                    return rows
                if value:
                    rows.append(value)
        except (OSError, ValueError):
            pass
        raise DrillError('psql snapshot query failed (external details suppressed)')

    def close(self):
        if self.process.poll() is None:
            try:
                self.process.stdin.write('ROLLBACK;\n\\q\n')
                self.process.stdin.flush()
                self.process.wait(timeout=5)
            except (OSError, ValueError, subprocess.TimeoutExpired):
                self.process.kill()
                self.process.wait()
        for stream in (self.process.stdin, self.process.stdout):
            stream.close()

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


def json_rows(reader, sql):
    return [json.loads(x) for x in reader.query(sql)]


def digest_rows(rows):
    h = hashlib.sha256()
    count = 0
    for row in rows:
        h.update(json.dumps(row, sort_keys=True, separators=(',', ':'),
                            ensure_ascii=True).encode('ascii') + b'\n')
        count += 1
    return {'rows': count, 'sha256': h.hexdigest()}


def sequences(reader):
    names = json_rows(reader, """SELECT json_build_array(n.nspname,c.relname)
        FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace
        WHERE c.relkind='S' AND n.nspname !~ '^pg_' AND n.nspname <> 'information_schema'
        ORDER BY n.nspname,c.relname;""")
    return {'.'.join(name): json_rows(reader,
            f'SELECT json_build_array(last_value,is_called) FROM {ident(name[0])}.{ident(name[1])};')[0]
            for name in names}


def manifest(reader, expected_migrations):
    tables = json_rows(reader, """SELECT json_build_array(n.nspname,c.relname,
        (SELECT json_agg(a.attname ORDER BY k.ord) FROM pg_index i
         CROSS JOIN LATERAL unnest(i.indkey) WITH ORDINALITY k(num,ord)
         JOIN pg_attribute a ON a.attrelid=c.oid AND a.attnum=k.num
         WHERE i.indrelid=c.oid AND i.indisprimary))
        FROM pg_class c JOIN pg_namespace n ON n.oid=c.relnamespace
        WHERE c.relkind IN ('r','p') AND n.nspname !~ '^pg_'
          AND n.nspname <> 'information_schema' ORDER BY n.nspname,c.relname;""")
    if not REQUIRED <= {t[1] for t in tables if t[0] == 'oly_cell'}:
        raise DrillError('required OLY authority tables are missing')
    migrations = json_rows(reader, 'SELECT json_build_array(version,candidate) '
                           'FROM oly_cell.schema_migrations ORDER BY version;')
    if migrations != expected_migrations:
        raise DrillError('schema migrations differ from repository migration chain')
    result = {}
    for schema, table, keys in tables:
        if not keys:
            raise DrillError('table lacks a complete primary key: ' + schema + '.' + table)
        name = ident(schema) + '.' + ident(table)
        # Hash server JSON text directly: decoding through Python float would
        # lose precision for numeric/JSON numbers above binary64 precision.
        rows = reader.query(f'SELECT row_to_json(t) FROM ONLY {name} t ORDER BY ' +
                            ','.join(ident(k) for k in keys) + ';')
        result[schema + '.' + table] = {'key': keys, **digest_rows(rows)}
    broken = reader.query("""SELECT 1 FROM oly_cell.stream_heads h
        LEFT JOIN LATERAL (SELECT count(*) n,coalesce(max(seq),0) m
        FROM oly_cell.facts f WHERE f.tenant_id=h.tenant_id AND f.stream_id=h.stream_id) f ON true
        WHERE h.head_seq<>f.n OR h.head_seq<>f.m LIMIT 1;""")
    if broken:
        raise DrillError('fact sequence/head invariant failed')
    # Pre-0012 receipts can be unmetered. Pre-0014 slots still count, but
    # their NULL byte markers contribute nothing, even on bounded accounts.
    broken = reader.query("""WITH occupancy AS (
        SELECT tenant_id,partition_id,principal_id,count(*) AS used,
               sum(admission_bytes) AS used_bytes
        FROM oly_cell.receipts
        WHERE admission_metered AND state IN ('accepted','running')
        GROUP BY tenant_id,partition_id,principal_id)
        SELECT 1 FROM oly_cell.admission_accounts a
        FULL JOIN occupancy o USING (tenant_id,partition_id,principal_id)
        WHERE a.pending IS DISTINCT FROM coalesce(o.used,0)
           OR a.max_pending IS NULL OR a.pending > a.max_pending
           OR a.pending_bytes IS DISTINCT FROM coalesce(o.used_bytes,0)
           OR (a.max_pending_bytes IS NOT NULL AND a.pending_bytes > a.max_pending_bytes)
        LIMIT 1;""")
    if broken:
        raise DrillError('admission account occupancy invariant failed')
    # Recompute each live marker independently. Count the inbox once, even
    # with multiple tasks. Terminal origins retain the amount at release and
    # may acquire later tasks, so their current inputs cannot prove that amount.
    broken = reader.query("""SELECT 1 FROM oly_cell.receipts r
        LEFT JOIN oly_cell.inbox i USING (tenant_id,principal_id,stream_id,action,command_id,state)
        WHERE r.admission_bytes IS NOT NULL AND (
            NOT r.admission_metered OR r.admission_bytes < 0 OR
            (r.state IN ('accepted','running') AND r.admission_bytes IS DISTINCT FROM
                octet_length(i.canonical_input) + coalesce((
                    SELECT sum(octet_length(t.input)) FROM oly_cell.tasks t
                    WHERE (t.tenant_id,t.origin_principal_id,t.stream_id,t.origin_action,
                           t.origin_command_id,t.partition_id) =
                          (r.tenant_id,r.principal_id,r.stream_id,r.action,
                           r.command_id,r.partition_id)),0)))
        LIMIT 1;""")
    if broken:
        raise DrillError('admission receipt bytes invariant failed')
    invalid = reader.query("""SELECT 1 FROM pg_constraint c JOIN pg_namespace n
        ON n.oid=c.connamespace WHERE n.nspname='oly_cell' AND NOT c.convalidated LIMIT 1;""")
    if invalid:
        raise DrillError('unvalidated OLY constraint')
    return {'tables': result, 'sequences': sequences(reader), 'migrations': migrations}


def schema_digest(tools, env, snapshot):
    text = tools.run('pg_dump', ['-w', '--schema-only', '--no-owner', '--no-privileges',
                               '--snapshot=' + snapshot], env)
    # PG17+ restrict tokens are random per invocation, unrelated to schema.
    text = '\n'.join(line for line in text.splitlines()
                     if not line.startswith(('\\restrict ', '\\unrestrict ')))
    return hashlib.sha256(text.encode('utf-8')).hexdigest()


def compare(before, after):
    if before != after:
        changes = [key for key in ('tables', 'sequences', 'migrations', 'schema_sha256')
                   if before.get(key) != after.get(key)]
        raise DrillError('restore verification mismatch: ' + ', '.join(changes))


def create_database(tools, conn, prefix):
    name = prefix + uuid.uuid4().hex
    # CREATE without IF NOT EXISTS is the ownership fence: collision fails closed.
    tools.sql(environment(conn), f'CREATE DATABASE {ident(name)} TEMPLATE template0;')
    return name


def verify(conn, tools, report):
    expected = [[int(p.name[:4]), p.stem] for p in
                sorted((Path(__file__).resolve().parent.parent / 'schema').glob('[0-9][0-9][0-9][0-9]_*.sql'))]
    if ([12, '0012_admission_quota'] not in expected or
            [14, '0014_admission_bytes'] not in expected or
            [15, '0015_admission_account_lifecycle'] not in expected or
            [16, '0016_command_deadline_expiry'] not in expected or
            [17, '0017_world_roles'] not in expected or
            [18, '0018_scenes'] not in expected or
            [19, '0019_memory_scopes'] not in expected or
            [20, '0020_budget'] not in expected or
            [21, '0021_timeline'] not in expected or
            [22, '0022_budget_transfer'] not in expected or
            [23, '0023_director'] not in expected or
            [24, '0024_entitlement'] not in expected or
            [25, '0025_entitlement_roles'] not in expected or
            [26, '0026_director_runtime'] not in expected or
            [27, '0027_director_consumption'] not in expected or
            [28, '0028_director_memory'] not in expected or
            [29, '0029_director_batches'] not in expected or
            [30, '0030_budget_reservation_expiry'] not in expected or
            [31, '0031_scene_message_governance'] not in expected or
            [32, '0032_timeline_retention'] not in expected or
            [33, '0033_memory_forget'] not in expected or
            [34, '0034_legacy_backlog_drain'] not in expected or
            [35, '0035_partition_share_lock'] not in expected or
            [36, '0036_director_autonomy'] not in expected or
            [37, '0037_director_autonomy_default_pause'] not in expected or
            [38, '0038_memory_shares'] not in expected or
            [39, '0039_memory_embeddings'] not in expected or
            [40, '0040_memory_contexts'] not in expected or
            [version for version, _ in expected] != list(range(1, len(expected) + 1))):
        raise DrillError('repository schema migration chain missing or incomplete')
    source_env = environment(conn)
    report.update(boundary=BOUNDARY, tools={'paths': tools.paths, 'versions': tools.versions},
                  source={'host': conn['PGHOST'], 'port': conn['PGPORT'], 'database': conn['PGDATABASE']},
                  restore_database=None, restore_retained=True)
    with tempfile.TemporaryDirectory(prefix='oly_n4_') as temporary:
        archive = str(Path(temporary) / 'backup.dump')
        with Snapshot(tools, source_env) as source:
            version = int(source.query("SELECT current_setting('server_version_num');")[0])
            client_major = int(re.search(r'PostgreSQL\) (\d+)', tools.versions['pg_dump'])[1])
            if version // 10000 != client_major or version < 170000:
                raise DrillError('server/client major version mismatch or server below 17')
            report['server_version_num'] = version
            before = manifest(source, expected)
            before['schema_sha256'] = schema_digest(tools, source_env, source.snapshot)
            tools.run('pg_dump', ['-w', '--format=custom', '--snapshot=' + source.snapshot,
                                 '--file=' + archive], source_env)
            if sequences(source) != before['sequences']:
                raise DrillError('source sequences changed during backup; quiesce writers')
            report['archive_bytes'] = Path(archive).stat().st_size
            report['archive_sha256'] = hashlib.sha256(Path(archive).read_bytes()).hexdigest()
            target = create_database(tools, conn, 'oly_n4_restore_')
            report['restore_database'] = target
            target_env = environment(conn, target)
            tools.run('pg_restore', ['-w', '--exit-on-error', '--single-transaction',
                                    '--no-owner', '--no-privileges', '--dbname=' + target,
                                    archive], target_env)
            with Snapshot(tools, target_env) as restored:
                after = manifest(restored, expected)
                after['schema_sha256'] = schema_digest(tools, target_env, restored.snapshot)
            compare(before, after)
            if sequences(source) != before['sequences']:
                raise DrillError('source sequences changed during drill; quiesce writers')
            report.update(status='passed', verified=before)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dsn-env', required=True, help='environment variable holding source URL')
    parser.add_argument('--source-db', required=True, help='explicit dedicated source database name')
    parser.add_argument('--pg-bin', required=True, help='absolute PostgreSQL client directory')
    args = parser.parse_args()
    report = {'status': 'failed', 'boundary': BOUNDARY}
    try:
        conn = connection(os.environ.get(args.dsn_env, ''), args.source_db)
        tools = Tools(args.pg_bin)
        verify(conn, tools, report)
    except DrillError as error:
        report['error'] = str(error)
    except Exception:
        report['error'] = 'internal drill failure (details suppressed)'
    print(json.dumps(report, sort_keys=True))
    return 0 if report['status'] == 'passed' else 1


if __name__ == '__main__':
    sys.exit(main())
