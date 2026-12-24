"""Opt-in two-role production deployment smoke test (admin vs runtime DB roles).

Run:
  python -I -B -m unittest discover -s scripts -p 'test_two_role_deployment.py' -v

Environment (all required for the process test):
  OLY_DEPLOY_SMOKE_DSN      admin loopback DSN ending in `_test`
                            (e.g. postgresql://postgres@127.0.0.1:55432/oly_continuous_test)
  OLY_DEPLOY_SMOKE_PG_BIN   absolute PostgreSQL client bin directory (17+)
  OLY_DEPLOY_SMOKE_BIN_DIR  absolute directory containing oly-server, oly-task-worker,
                            oly-supervisor and oly-provision

The test creates a fresh UUID database, applies migrations 1..35, provisions authority
via `oly-provision`, provisions the least-privilege runtime group role via
`provision_postgres_runtime_role.py`, creates two separate LOGIN roles that only hold
membership in that group, and starts the real `oly-server` and `oly-task-worker`
processes against a loopback OpenAI-compatible stub. It verifies readiness, metrics,
bootstrap token exchange, signed stream creation, durable text-task closure across the
two processes, credential/knowledge persistence across a server restart, then launches
both roles under `oly-supervisor` (worker crash restart, task completion after restart,
ordered graceful shutdown and fail-fast exit 2 on rejected child configuration), and
cleans up its temporary database and roles. It never prints DSNs, keys or tokens.
"""
from __future__ import annotations

import http.client
import json
import os
from pathlib import Path
import re
import secrets
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

import verify_postgres_logical_backup as pg


CROCKFORD = '0123456789ABCDEFGHJKMNPQRSTVWXYZ'
BITREV = bytes(int(f'{value:08b}'[::-1], 2) for value in range(256))


def encode_ulid(raw: bytes) -> str:
    """Project v1 text frame: byte bits are reversed, then bytes are little-endian."""
    if len(raw) != 16:
        raise ValueError('ULID bytes must be 16')
    value = int.from_bytes(bytes(BITREV[byte] for byte in raw), 'little')
    chars = []
    for shift in range(125, -1, -5):
        chars.append(CROCKFORD[(value >> shift) & 31])
    return ''.join(chars)


def decode_ulid(text: str) -> bytes:
    if len(text) != 26 or text[0] not in '01234567':
        raise ValueError('invalid project ULID text')
    value = 0
    for char in text.upper():
        index = CROCKFORD.find(char)
        if index < 0:
            raise ValueError('invalid project ULID text')
        value = (value << 5) | index
    return bytes(BITREV[byte] for byte in value.to_bytes(16, 'little'))


def random_ulid(ms: int) -> str:
    raw = ms.to_bytes(6, 'big') + secrets.token_bytes(10)
    return encode_ulid(raw)


def partition_for(tenant: bytes, stream: bytes) -> int:
    """Matches cell::partition_for: FNV-1a-64 over tenant||stream, low 16 bits."""
    value = 14695981039346656037
    for chunk in (tenant, stream):
        for byte in chunk:
            value ^= byte
            value = (value * 1099511628211) & 0xFFFFFFFFFFFFFFFF
    return value % 65536


def stream_for_partition(tenant: bytes, partition: int, ms: int) -> bytes:
    prefix = ms.to_bytes(6, 'big')
    for _ in range(4_000_000):
        candidate = prefix + secrets.token_bytes(10)
        if partition_for(tenant, candidate) == partition:
            return candidate
    raise AssertionError('could not derive stream ULID for partition')


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        sock.bind(('127.0.0.1', 0))
        return sock.getsockname()[1]


def clean_env(extra: dict[str, str], pg_bin: str) -> dict[str, str]:
    """Drop inherited OLY_*/PG* settings so the smoke runs only with explicit inputs."""
    env = {k: v for k, v in os.environ.items()
           if not k.startswith('OLY_') and not k.upper().startswith('PG')}
    env['PATH'] = pg_bin + os.pathsep + env.get('PATH', '')
    env.update(extra)
    return env


def http_request(port: int, method: str, path: str, body=None, token: str | None = None,
                 timeout: float = 10.0):
    conn = http.client.HTTPConnection('127.0.0.1', port, timeout=timeout)
    headers = {}
    payload = None
    if body is not None:
        payload = json.dumps(body).encode('utf-8')
        headers['Content-Type'] = 'application/json'
    if token is not None:
        headers['Authorization'] = 'Bearer ' + token
    try:
        conn.request(method, path, body=payload, headers=headers)
        response = conn.getresponse()
        raw = response.read()
        return response.status, raw
    finally:
        conn.close()


class ModelStub:
    """Minimal OpenAI-compatible loopback endpoint; counts requests and validates path."""

    def __init__(self) -> None:
        self.requests = []
        self.lock = threading.Lock()
        stub = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = 'HTTP/1.1'

            def do_POST(self):  # noqa: N802 - stdlib naming
                length = int(self.headers.get('Content-Length', '0') or 0)
                raw = self.rfile.read(length)
                with stub.lock:
                    stub.requests.append((self.path, raw))
                body = json.dumps({
                    'choices': [{'message': {'content': 'smoke model answer'}}],
                    'usage': {'prompt_tokens': 4, 'completion_tokens': 2},
                }).encode('utf-8')
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)

            def log_message(self, *args):
                return

        self.server = ThreadingHTTPServer(('127.0.0.1', 0), Handler)
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self) -> None:
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=5)


class Child:
    def __init__(self, argv: list[str], env: dict[str, str], cwd: Path, log_path: Path,
                 creationflags: int = 0) -> None:
        self.log_path = log_path
        self._log = open(log_path, 'wb')
        self.proc = subprocess.Popen(argv, env=env, cwd=str(cwd), stdin=subprocess.DEVNULL,
                                     stdout=self._log, stderr=subprocess.STDOUT,
                                     creationflags=creationflags)
        self.argv = argv

    def running(self) -> bool:
        return self.proc.poll() is None

    def stop(self) -> None:
        if self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait(timeout=10)
        if self._log is not None:
            self._log.close()
            self._log = None

    def log_text(self, limit: int = 4000) -> str:
        try:
            with open(self.log_path, 'rb') as handle:
                data = handle.read()
        except OSError:
            return ''
        return data[-limit:].decode('utf-8', errors='replace')


def wait_http(port: int, path: str, predicate, timeout: float, label: str,
              token: str | None = None) -> bytes:
    deadline = time.monotonic() + timeout
    last = 'no response'
    while time.monotonic() < deadline:
        try:
            status, raw = http_request(port, 'GET', path, token=token, timeout=2.0)
            if predicate(status, raw):
                return raw
            last = f'status={status} body={raw[:200]!r}'
        except OSError as exc:
            last = type(exc).__name__
        time.sleep(0.1)
    raise AssertionError(f'timed out waiting for {label}: {last}')


def wait_tcp(port: int, timeout: float, label: str) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(('127.0.0.1', port), timeout=1.0):
                return
        except OSError:
            time.sleep(0.1)
    raise AssertionError(f'timed out waiting for {label} listener')


def url_host(host: str) -> str:
    return f'[{host}]' if ':' in host else host


def dsn_for(conn: dict[str, str], database: str, user: str) -> str:
    return f"postgresql://{user}@{url_host(conn['PGHOST'])}:{conn['PGPORT']}/{database}"


class Helpers(unittest.TestCase):
    def test_ulid_text_roundtrip_matches_project_v1(self):
        # Project v1: bytes[0] high bit appears as the last text bit ('...1').
        raw = bytes([0x80]) + bytes(15)
        self.assertEqual(encode_ulid(raw), '0' * 25 + '1')
        self.assertEqual(decode_ulid('0' * 25 + '1'), raw)
        for _ in range(32):
            value = secrets.token_bytes(16)
            text = encode_ulid(value)
            self.assertEqual(len(text), 26)
            self.assertIn(text[0], '01234567')
            self.assertEqual(decode_ulid(text), value)
            self.assertEqual(decode_ulid(text.lower()), value)

    def test_partition_hash_and_stream_search(self):
        tenant = bytes.fromhex('80' + '00' * 15)
        stream = bytes.fromhex('40' + '00' * 15)
        # Same vectors as PostgreSQL oly_cell.partition_v1 (project v1 text decoding).
        self.assertEqual(partition_for(tenant, stream), 9701)
        self.assertEqual(partition_for(bytes.fromhex('11' + '22' * 15),
                                       bytes.fromhex('33' + '44' * 15)), 25601)
        found = stream_for_partition(tenant, 7, 1798000000000)
        self.assertEqual(len(found), 16)
        self.assertEqual(partition_for(tenant, found), 7)


def _env_ready() -> bool:
    return bool(os.getenv('OLY_DEPLOY_SMOKE_DSN') and os.getenv('OLY_DEPLOY_SMOKE_PG_BIN')
                and os.getenv('OLY_DEPLOY_SMOKE_BIN_DIR'))


@unittest.skipUnless(_env_ready(), 'set OLY_DEPLOY_SMOKE_DSN/OLY_DEPLOY_SMOKE_PG_BIN/'
                                   'OLY_DEPLOY_SMOKE_BIN_DIR for the two-role deployment smoke')
class TwoRoleDeployment(unittest.TestCase):
    def test_production_two_role_smoke(self):
        admin_dsn = os.environ['OLY_DEPLOY_SMOKE_DSN']
        pg_bin = str(Path(os.environ['OLY_DEPLOY_SMOKE_PG_BIN']).resolve(strict=True))
        bin_dir = Path(os.environ['OLY_DEPLOY_SMOKE_BIN_DIR']).resolve(strict=True)
        root = Path(__file__).resolve().parents[1]
        scripts = Path(__file__).resolve().parent
        ext = '.exe' if os.name == 'nt' else ''
        server_exe = str(bin_dir / ('oly-server' + ext))
        worker_exe = str(bin_dir / ('oly-task-worker' + ext))
        supervisor_exe = str(bin_dir / ('oly-supervisor' + ext))
        provision_exe = str(bin_dir / ('oly-provision' + ext))
        for path in (server_exe, worker_exe, supervisor_exe, provision_exe):
            self.assertTrue(Path(path).is_file(), path)

        conn = pg.connection(admin_dsn, 'oly_continuous_test')
        tools = pg.Tools(pg_bin)
        database = pg.create_database(tools, conn, 'oly_deploy_smoke_')
        db_env = pg.environment(conn, database)

        runtime_role = 'oly_deploy_rt_' + secrets.token_hex(4)
        server_login = 'oly_deploy_srv_' + secrets.token_hex(4)
        worker_login = 'oly_deploy_wrk_' + secrets.token_hex(4)
        roles_created = []

        workdir_obj = tempfile.TemporaryDirectory(prefix='oly-deploy-smoke-')
        self.addCleanup(workdir_obj.cleanup)
        workdir = Path(workdir_obj.name)

        def admin_sql(statement: str) -> str:
            return tools.sql(db_env, statement)

        def drop_roles() -> None:
            for role in reversed(roles_created):
                try:
                    admin_sql(f'DROP ROLE IF EXISTS {pg.ident(role)};')
                except Exception:
                    pass
            roles_created.clear()

        def drop_database() -> None:
            admin_env = pg.environment(conn)
            try:
                tools.sql(admin_env, f'DROP DATABASE IF EXISTS {pg.ident(database)} WITH (FORCE);')
            except Exception:
                pass

        self.addCleanup(drop_roles)
        self.addCleanup(drop_database)

        # ── 1. Apply the full schema chain as the admin role ────────────────
        migrations = sorted((root / 'schema').glob('[0-9][0-9][0-9][0-9]_*.sql'))
        self.assertEqual(len(migrations), 35)
        for migration in migrations:
            tools.sql(db_env, migration.read_text(encoding='utf-8'))

        now_ms = int(admin_sql('SELECT oly_cell.wall_ms();').strip())

        # ── 2. Provision authority (partition owner + issuer window) ───────
        partition = 7
        tenant_raw = now_ms.to_bytes(6, 'big') + secrets.token_bytes(10)
        tenant = encode_ulid(tenant_raw)
        cell = random_ulid(now_ms)
        provision_command = random_ulid(now_ms)
        platform_owner = random_ulid(now_ms)
        stream_raw = stream_for_partition(tenant_raw, partition, now_ms)
        stream = encode_ulid(stream_raw)
        key_reference = 'smoke-cell-signing-v1'
        issue_from = now_ms - 3600 * 1000
        issue_until = now_ms + 23 * 3600 * 1000
        signing_key = secrets.token_hex(32)
        key_file = workdir / 'issuer.hex'
        key_file.write_text(signing_key, encoding='ascii')
        provision_config = {
            'schema': 1,
            'tenant': tenant,
            'partition': partition,
            'command': provision_command,
            'cell': cell,
            'epoch': 1,
            'issuer': {
                'generation': 1,
                'issue_from_ms': issue_from,
                'issue_until_ms': issue_until,
                'max_window_ms': 3600000,
                'key_reference': key_reference,
                'key_file': 'issuer.hex',
            },
            'quotas': [],
        }
        provision_path = workdir / 'provision.json'
        provision_path.write_text(json.dumps(provision_config), encoding='utf-8')
        provision_env = clean_env({'OLY_PROVISION_DSN': dsn_for(conn, database, conn['PGUSER'])},
                                  pg_bin)
        provision = subprocess.run([provision_exe, '--config', str(provision_path)],
                                   env=provision_env, capture_output=True, text=True,
                                   encoding='utf-8', timeout=60)
        self.assertEqual(provision.returncode, 0, provision.stdout[-1000:])
        self.assertEqual(json.loads(provision.stdout)['status'], 'provisioned')

        # ── 3. Provision the least-privilege runtime group and two logins ──
        role_env = clean_env({'OLY_DEPLOY_ADMIN_DSN': dsn_for(conn, database, conn['PGUSER'])},
                             pg_bin)
        role_script = subprocess.run(
            [sys.executable, '-I', str(scripts / 'provision_postgres_runtime_role.py'),
             '--dsn-env', 'OLY_DEPLOY_ADMIN_DSN', '--pg-bin', pg_bin, '--role', runtime_role],
            env=role_env, capture_output=True, text=True, encoding='utf-8', timeout=120)
        self.assertEqual(role_script.returncode, 0, role_script.stderr[-500:])
        self.assertEqual(json.loads(role_script.stdout)['status'], 'provisioned')
        roles_created.append(runtime_role)
        for login in (server_login, worker_login):
            admin_sql(f'CREATE ROLE {pg.ident(login)} LOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE '
                      f'NOREPLICATION NOBYPASSRLS; GRANT {pg.ident(runtime_role)} TO '
                      f'{pg.ident(login)};')
            roles_created.append(login)

        # ── 4. Loopback model provider stub + processes ────────────────────
        stub = ModelStub()
        self.addCleanup(stub.close)
        server_port = free_port()
        ops_port = free_port()
        data_root = workdir / 'server-root'
        bootstrap_token = secrets.token_urlsafe(32)
        bootstrap_file = workdir / 'bootstrap.token'
        bootstrap_file.write_text(bootstrap_token + '\n', encoding='ascii')

        server_env = clean_env({
            'OLY_CELL_DSN': dsn_for(conn, database, server_login),
            'OLY_CELL_TENANT': tenant,
            'OLY_CELL_OWNER_CELL': cell,
            'OLY_CELL_OWNER_EPOCH': '1',
            'OLY_CELL_BOOTSTRAP': '0',
            'OLY_CELL_SIGNING_GENERATION': '1',
            'OLY_CELL_ISSUE_FROM_MS': str(issue_from),
            'OLY_CELL_ISSUE_UNTIL_MS': str(issue_until),
            'OLY_CELL_MAX_WINDOW_MS': '3600000',
            'OLY_CELL_KEY_REFERENCE': key_reference,
            'OLY_CELL_SIGNING_KEY_FILE': str(key_file),
            'OLY_CELL_POOL_SIZE': '4',
            'OLY_LLM_HOST': '127.0.0.1',
            'OLY_LLM_PORT': str(stub.port),
            'OLY_LLM_MODEL': 'smoke-model',
            'OLY_LLM_TARGET': '/v1/chat/completions',
            'OLY_PLATFORM_OWNER': platform_owner,
            'OLY_API_BOOTSTRAP_TOKEN_FILE': str(bootstrap_file),
            'OLY_TEXT_TASK_PROVIDER': 'http',
            'OLY_TEXT_TASK_MODEL': 'smoke-model',
            'OLY_TEXT_TASK_CONFIG_VERSION': 'cfg-v1',
            'OLY_TEXT_TASK_MAX_OUTPUT_BYTES': '64',
            'OLY_TEXT_TASK_PARTITION': str(partition),
        }, pg_bin)
        worker_env = clean_env({
            'OLY_CELL_DSN': dsn_for(conn, database, worker_login),
            'OLY_CELL_PARTITION': str(partition),
            'OLY_CELL_OWNER_EPOCH': '1',
            'OLY_TEXT_TASK_PROVIDER': 'http',
            'OLY_TEXT_TASK_MODEL': 'smoke-model',
            'OLY_TEXT_TASK_CONFIG_VERSION': 'cfg-v1',
            'OLY_LLM_HOST': '127.0.0.1',
            'OLY_LLM_PORT': str(stub.port),
            'OLY_LLM_MODEL': 'smoke-model',
            'OLY_LLM_TARGET': '/v1/chat/completions',
            'OLY_TASK_OPS_PORT': str(ops_port),
            'OLY_TASK_PUMP_INTERVAL_MS': '50',
            'OLY_TASK_MAX_IN_FLIGHT': '2',
        }, pg_bin)

        children: list[Child] = []

        def start_server() -> tuple[Child, str]:
            child = Child([server_exe, '--production', str(server_port), str(data_root)],
                          server_env, workdir, workdir / f'server-{len(children)}.log')
            children.append(child)
            self.addCleanup(child.stop)
            wait_tcp(server_port, 30, 'server')
            deadline = time.monotonic() + 30
            token = None
            last = 'no response'
            while time.monotonic() < deadline:
                if not child.running():
                    raise AssertionError('server exited during startup: '
                                         + child.log_text(2000))
                status, raw = http_request(server_port, 'POST', '/v1/auth/tokens',
                                           {'principal_id': platform_owner}, bootstrap_token)
                if status == 200:
                    token = json.loads(raw)['token']
                    break
                last = f'status={status} body={raw[:200]!r}'
                time.sleep(0.1)
            self.assertIsNotNone(token, f'bootstrap exchange did not succeed: {last}')
            wait_http(server_port, '/v1/health/live', lambda s, b: s == 200, 30,
                      'server live', token)
            wait_http(server_port, '/v1/health/ready', lambda s, b: s == 200, 30,
                      'server ready', token)
            return child, token

        server, owner_token = start_server()
        worker = Child([worker_exe], worker_env, workdir, workdir / 'worker.log')
        children.append(worker)
        self.addCleanup(worker.stop)
        try:
            wait_http(ops_port, '/health/live', lambda s, b: s == 200, 30, 'worker live')
            wait_http(ops_port, '/health/ready', lambda s, b: s == 200, 30, 'worker ready')
        except AssertionError:
            raise AssertionError('worker not ready; running=' + str(worker.running())
                                 + ' log=' + worker.log_text(2000))

        # ── 5. Metrics, stream and model task ─────────────────────────────
        status, raw = http_request(server_port, 'GET', '/v1/metrics', token=owner_token)
        self.assertEqual(status, 200)
        self.assertIn(b'oly_http_requests_total', raw)
        self.assertIn(b'oly_auth_external_exchange_succeeded_total', raw)

        status, raw = http_request(server_port, 'POST', '/v1/cell/streams', {
            'stream': stream,
            'command': random_ulid(int(time.time() * 1000)),
            'state': 'initial-state',
            'payload_hex': '0001ff',
            'kind': 'world.created',
            'acl': [{'principal': platform_owner, 'permissions': 255}],
        }, owner_token)
        self.assertEqual(status, 201, raw[:600])

        task_command = random_ulid(int(time.time() * 1000))
        status, raw = http_request(
            server_port, 'POST', f'/v1/cell/streams/{stream}/model-tasks', {
                'command': task_command,
                'prompt': 'hello product',
                'max_output_bytes': 32,
            }, owner_token)
        self.assertEqual(status, 202, raw[:600])
        accepted = json.loads(raw)
        receipt = accepted['receipt']

        deadline = time.monotonic() + 45
        committed = None
        while time.monotonic() < deadline:
            status, raw = http_request(server_port, 'POST', '/v1/cell/receipts', receipt,
                                       owner_token)
            if status == 200:
                probe = json.loads(raw)
                found = probe.get('receipt', {})
                if probe.get('state') == 'found' and found.get('state') == 'committed' \
                        and found.get('result_code') == 'model-text-ok':
                    committed = found
                    break
            time.sleep(0.1)
        self.assertIsNotNone(committed, 'model task did not reach committed; worker log tail: '
                             + worker.log_text(1200))
        self.assertTrue(committed.get('result_hex'), 'committed receipt lacks result bytes')
        self.assertEqual(len(stub.requests), 1)
        stub_path, stub_body = stub.requests[0]
        self.assertEqual(stub_path, '/v1/chat/completions')
        self.assertIn('hello product', stub_body.decode('utf-8', errors='replace'))

        status, raw = http_request(server_port, 'GET',
                                   f'/v1/cell/streams/{stream}/history?max_events=16',
                                   token=owner_token)
        self.assertEqual(status, 200, raw[:400])
        history = json.loads(raw)
        kinds = [fact['kind'] for fact in history['facts']]
        self.assertGreaterEqual(history['upper_bound'], 2)
        self.assertIn('model.text.completed', kinds)

        # Logs must never contain bootstrap credentials or key material.
        for child in (server, worker):
            text = child.log_text(65536)
            self.assertNotIn(bootstrap_token, text)
            self.assertNotIn(signing_key, text)

        # ── 6. Restart the server on the same runtime DSN and data root ────
        server.stop()
        server, restarted_token = start_server()
        status, raw = http_request(server_port, 'GET', '/v1/me', token=owner_token)
        self.assertEqual(status, 200, raw[:400])
        self.assertEqual(json.loads(raw)['principal_id'], platform_owner)

        status, raw = http_request(server_port, 'POST', '/v1/cell/receipts', receipt,
                                   restarted_token)
        self.assertEqual(status, 200, raw[:400])
        probe = json.loads(raw)
        self.assertEqual(probe['state'], 'found')
        self.assertEqual(probe['receipt']['state'], 'committed')

        status, raw = http_request(server_port, 'GET',
                                   f'/v1/cell/streams/{stream}/history?max_events=16',
                                   token=restarted_token)
        self.assertEqual(status, 200, raw[:400])
        self.assertIn('model.text.completed', [f['kind'] for f in json.loads(raw)['facts']])

        # Worker remained ready through the whole sequence.
        status, raw = http_request(ops_port, 'GET', '/health/ready', timeout=5)
        self.assertEqual(status, 200)
        status, raw = http_request(ops_port, 'GET', '/metrics', timeout=5)
        self.assertEqual(status, 200)
        self.assertIn(b'oly_task_worker_pump_duration_seconds_count', raw)

        # ── 7. Unified supervisor: both roles, crash restart, ordered stop ──
        server.stop()
        worker.stop()
        sup_server_port = free_port()
        sup_ops_port = free_port()
        supervisor_env = dict(server_env)
        supervisor_env.update({
            'OLY_CELL_PARTITION': str(partition),
            'OLY_TASK_OPS_PORT': str(sup_ops_port),
            'OLY_TASK_PUMP_INTERVAL_MS': '50',
            'OLY_TASK_MAX_IN_FLIGHT': '2',
        })
        new_group = getattr(subprocess, 'CREATE_NEW_PROCESS_GROUP', 0) if os.name == 'nt' else 0
        supervisor = Child(
            [supervisor_exe, '--production', str(sup_server_port), str(data_root)],
            supervisor_env, workdir, workdir / 'supervisor.log', creationflags=new_group)
        children.append(supervisor)
        self.addCleanup(supervisor.stop)
        wait_tcp(sup_server_port, 30, 'supervisor server listener')
        wait_http(sup_ops_port, '/health/live', lambda s, b: s == 200, 30,
                  'supervisor worker live')
        wait_http(sup_ops_port, '/health/ready', lambda s, b: s == 200, 30,
                  'supervisor worker ready')
        wait_http(sup_server_port, '/v1/health/ready', lambda s, b: s == 200, 30,
                  'supervisor server ready', restarted_token)

        def sup_log() -> str:
            return supervisor.log_text(65536)

        def worker_pids() -> list[int]:
            return [int(value) for value in re.findall(
                r'\[supervisor\] started role=worker pid=(\d+)', sup_log())]

        deadline = time.monotonic() + 15
        while time.monotonic() < deadline and len(worker_pids()) < 1:
            time.sleep(0.05)
        first_worker_pids = worker_pids()
        self.assertEqual(len(first_worker_pids), 1, sup_log()[-1500:])

        # Crash the worker hard; the supervisor relaunches it and the task path recovers.
        os.kill(first_worker_pids[0], signal.SIGTERM)
        deadline = time.monotonic() + 20
        restarted_pids: list[int] = []
        while time.monotonic() < deadline:
            pids = worker_pids()
            if len(pids) >= 2 and pids[-1] != first_worker_pids[0]:
                restarted_pids = pids
                break
            time.sleep(0.05)
        self.assertGreaterEqual(len(restarted_pids), 2, sup_log()[-2000:])
        self.assertIn('[supervisor] exit role=worker code=', sup_log())
        wait_http(sup_ops_port, '/health/live', lambda s, b: s == 200, 30,
                  'restarted supervisor worker live')
        wait_http(sup_ops_port, '/health/ready', lambda s, b: s == 200, 30,
                  'restarted supervisor worker ready')

        task2_command = random_ulid(int(time.time() * 1000))
        status, raw = http_request(
            sup_server_port, 'POST', f'/v1/cell/streams/{stream}/model-tasks', {
                'command': task2_command,
                'prompt': 'after worker restart',
                'max_output_bytes': 32,
            }, restarted_token)
        self.assertEqual(status, 202, raw[:600])
        second_receipt = json.loads(raw)['receipt']
        deadline = time.monotonic() + 45
        second_committed = None
        while time.monotonic() < deadline:
            status, raw = http_request(sup_server_port, 'POST', '/v1/cell/receipts',
                                       second_receipt, restarted_token)
            if status == 200:
                probe = json.loads(raw)
                found = probe.get('receipt', {})
                if probe.get('state') == 'found' and found.get('state') == 'committed' \
                        and found.get('result_code') == 'model-text-ok':
                    second_committed = found
                    break
            time.sleep(0.1)
        self.assertIsNotNone(second_committed,
                             'task after worker restart did not commit; log tail: '
                             + sup_log()[-1500:])
        self.assertEqual(len(stub.requests), 2)
        self.assertIn(b'after worker restart', stub.requests[1][1])

        # Graceful stop: server is asked to stop before the worker; both drain and exit 0.
        if os.name == 'nt':
            supervisor.proc.send_signal(signal.CTRL_BREAK_EVENT)
        else:
            supervisor.proc.terminate()
        sup_code = supervisor.proc.wait(timeout=45)
        sup_text = sup_log()
        self.assertEqual(sup_code, 0, sup_text[-2000:])
        self.assertIn('[supervisor] stop role=server', sup_text)
        self.assertIn('[supervisor] stop role=worker', sup_text)
        self.assertLess(sup_text.index('[supervisor] stop role=server'),
                        sup_text.index('[supervisor] stop role=worker'))
        self.assertIn('[supervisor] finished code=0', sup_text)
        self.assertNotIn(bootstrap_token, sup_text)

        # ── 8. Supervisor fails fast on rejected config / missing binaries ──
        bad_root = workdir / 'bad-root'
        bad = Child([supervisor_exe, '--production', str(free_port()), str(bad_root)],
                    clean_env({}, pg_bin), workdir, workdir / 'bad-supervisor.log',
                    creationflags=new_group)
        children.append(bad)
        self.addCleanup(bad.stop)
        self.assertEqual(bad.proc.wait(timeout=30), 2, bad.log_text(2000))
        bad_log = bad.log_text(65536)
        self.assertIn('[supervisor] finished code=2', bad_log)
        self.assertEqual(bad_log.count('[supervisor] start role=worker'), 1, bad_log[-1000:])
        self.assertFalse(bad_root.exists())

        empty_dir = workdir / 'empty-bin'
        empty_dir.mkdir()
        missing = Child([supervisor_exe, '--production', str(free_port()),
                         str(workdir / 'missing-root')],
                        clean_env({'OLY_SUPERVISOR_CHILD_DIR': str(empty_dir)}, pg_bin),
                        workdir, workdir / 'missing-supervisor.log', creationflags=new_group)
        children.append(missing)
        self.addCleanup(missing.stop)
        self.assertEqual(missing.proc.wait(timeout=20), 2, missing.log_text(2000))
        self.assertIn('missing child executable oly-server', missing.log_text(4096))


if __name__ == '__main__':
    unittest.main()
