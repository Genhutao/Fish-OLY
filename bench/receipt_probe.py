"""Loopback-only crash probe and open-loop receipt baseline for oly-server."""

import argparse
import asyncio
import contextlib
import json
import math
import os
from pathlib import Path
import platform
import re
import sys
import tempfile
from collections import Counter
from dataclasses import dataclass


HOST = "127.0.0.1"
STARTUP_TIMEOUT = 15
HTTP_TIMEOUT = 3
BODY_LIMIT = 2 * 1024 * 1024
READY = re.compile(
    rb"app listening addr=127\.0\.0\.1 port=(\d+) session=([0-9A-Z]{26}) token=([a-zA-Z0-9_-]+)"
    rb"(?: receipt_dispatch=(off|beat|ready) timing=([01]) tick_ms=(\d+) coalesce_ms=(\d+))?"
    rb"(?: session_store=(segments|shared))?"
)
INBOX_SAMPLE = re.compile(rb"receipt_inbox wait_us=(\d+)")
BATCH_SAMPLE = re.compile(rb"receipt_batch queue_us=(\d+) write_sync_us=(\d+) publish_us=(\d+) events=(\d+)")
SAMPLE_LIMIT = 8192
ULID = re.compile(r"[0-9A-HJKMNP-TV-Z]{26}")


class ProbeError(RuntimeError):
    pass


@dataclass(frozen=True)
class Address:
    port: int
    session: str
    token: str
    dispatch: str | None = None
    timing: bool = False
    tick_ms: int | None = None
    coalesce_ms: int | None = None
    session_store: str | None = None

    @property
    def messages(self):
        return f"/v1/sessions/{self.session}/messages"


class Client:
    def __init__(self, address):
        self.address = address
        self.writer = None
        self.connections = 0
        self.reuses = 0

    def close(self):
        if self.writer is not None:
            self.writer.close()
            self.writer = None

    async def request(self, method, path, body=None, key=None):
        data = b"" if body is None else json.dumps(body, separators=(",", ":")).encode()
        headers = [f"{method} {path} HTTP/1.1", f"Host: {HOST}:{self.address.port}",
                   f"Authorization: Bearer {self.address.token}", "Connection: keep-alive",
                   "Content-Type: application/json", f"Content-Length: {len(data)}"]
        if key is not None:
            headers += ["X-OLY-Durable-Receipt: 1", f"Idempotency-Key: {key}"]
        try:
            async with asyncio.timeout(HTTP_TIMEOUT):
                if self.writer is None:
                    self.reader, self.writer = await asyncio.open_connection(HOST, self.address.port)
                    self.connections += 1
                else:
                    self.reuses += 1
                self.writer.write("\r\n".join(headers).encode("ascii") + b"\r\n\r\n" + data)
                await self.writer.drain()
                head = await self.reader.readuntil(b"\r\n\r\n")
                start, *lines = head[:-4].split(b"\r\n")
                status = int(start.split(maxsplit=2)[1])
                fields = {}
                for line in lines:
                    name, value = line.split(b":", 1)
                    fields[name.lower()] = value.strip().lower()
                length = int(fields[b"content-length"])
                if b"transfer-encoding" in fields or not 0 <= length <= BODY_LIMIT:
                    raise ProbeError("unexpected HTTP body framing")
                raw = await self.reader.readexactly(length)
                result = json.loads(raw)
                if not isinstance(result, dict):
                    raise ProbeError("expected a JSON response object")
                if fields.get(b"connection") == b"close":
                    self.close()
                return status, result
        except (KeyError, IndexError, ValueError, asyncio.LimitOverrunError) as exc:
            self.close()
            raise ProbeError("malformed HTTP response") from exc
        except BaseException:
            self.close()
            raise


async def read_ready(proc, ready, samples):
    while line := await proc.stdout.readline():
        if samples is not None:
            if match := INBOX_SAMPLE.search(line):
                if len(samples["inbox"]) < SAMPLE_LIMIT:
                    samples["inbox"].append(int(match[1]))
            elif match := BATCH_SAMPLE.search(line):
                if len(samples["batches"]) < SAMPLE_LIMIT:
                    samples["batches"].append(tuple(map(int, match.groups())))
        if ready.done():
            continue
        match = READY.search(line)
        if match:
            port, session, token, dispatch, timing, tick, coalesce, store = match.groups()
            if 0 < int(port) <= 65535:
                ready.set_result(Address(int(port), session.decode(), token.decode(),
                                         dispatch.decode() if dispatch else None, timing == b"1",
                                         int(tick) if tick else None, int(coalesce) if coalesce else None,
                                         store.decode() if store else None))
    if not ready.done():
        ready.set_exception(ProbeError(f"server exited before announcing ready (exit {await proc.wait()})"))


async def kill(proc):
    if proc.returncode is None:
        try:
            proc.kill()
        except ProcessLookupError:
            pass
    return await asyncio.wait_for(proc.wait(), timeout=STARTUP_TIMEOUT)


@contextlib.asynccontextmanager
async def run_server(executable, root, args):
    env = {key: value for key, value in os.environ.items() if not key.upper().startswith("OLY_")}
    env.update(OLY_DURABLE_MESSAGE_RECEIPTS="1", OLY_LOG_LEVEL="info")
    if args.shared_journal:
        env["OLY_SHARED_SESSION_JOURNAL"] = "1"
    if args.dispatch is not None:
        env["OLY_RECEIPT_DISPATCH"] = args.dispatch
    if args.coalesce_ms is not None:
        env["OLY_WRITER_COALESCE_MS"] = str(args.coalesce_ms)
    samples = None
    if args.timing:
        env.update(OLY_RECEIPT_TIMING="1", OLY_LOG_WINDOW_MS="1", OLY_LOG_QUEUE_CAP="32768")
        samples = {"inbox": [], "batches": []}
    proc = await asyncio.create_subprocess_exec(
        str(executable), "0", str(root), env=env, cwd=root,
        stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT,
    )
    ready = asyncio.get_running_loop().create_future()
    drain = asyncio.create_task(read_ready(proc, ready, samples))
    try:
        address = await asyncio.wait_for(ready, timeout=STARTUP_TIMEOUT)
        if address.dispatch == "off" or (args.dispatch is not None and address.dispatch != args.dispatch):
            raise ProbeError("server did not advertise the requested receipt dispatch mode")
        if args.coalesce_ms is not None and address.coalesce_ms != args.coalesce_ms:
            raise ProbeError("server did not advertise the requested writer coalescing window")
        if args.shared_journal != (address.session_store == "shared"):
            raise ProbeError("server did not advertise the requested session backend")
        if args.timing and not address.timing:
            raise ProbeError("server did not advertise receipt timing")
        client = Client(address)
        try:
            status, session = await client.request("GET", f"/v1/sessions/{address.session}")
            if status != 200 or session.get("session_id") != address.session or proc.returncode is not None:
                raise ProbeError("started server did not pass the authenticated readiness check")
        finally:
            client.close()
        yield proc, address, samples
    finally:
        try:
            await kill(proc)
        finally:
            drain.cancel()
            await asyncio.gather(drain, return_exceptions=True)


def require(status, expected, operation):
    if status != expected:
        raise ProbeError(f"{operation}: expected HTTP {expected}, got {status}")


def command_id(response):
    cid = response.get("command_id")
    if not isinstance(cid, str) or not ULID.fullmatch(cid):
        raise ProbeError("response did not include a command ID")
    return cid


def receipt_seq(response):
    if response.get("state") != "committed" or response.get("durable") is not True:
        raise ProbeError("expected an explicitly durable committed receipt")
    events = response.get("result_events")
    if not isinstance(events, list) or len(events) != 1 or not isinstance(events[0], dict):
        raise ProbeError("expected one result event")
    event = events[0]
    seq = event.get("seq")
    if event.get("type") != "message.appended" or type(seq) is not int or seq < 0:
        raise ProbeError("expected a message.appended sequence in the receipt")
    return seq


async def pause(client):
    status, _ = await client.request(
        "POST", f"/v1/sessions/{client.address.session}/director",
        {"op": "pause", "mode": "autonomy"},
    )
    require(status, 202, "pause autonomy")
    async with asyncio.timeout(STARTUP_TIMEOUT):
        while True:
            status, state = await client.request("GET", f"/v1/sessions/{client.address.session}/state")
            require(status, 200, "verify autonomy pause")
            if state.get("paused") is True and state.get("frozen") is False:
                return
            await asyncio.sleep(0.02)


async def wait_receipt(client, cid, poll_seconds, timeout, on_poll=lambda: None):
    async with asyncio.timeout(timeout):
        while True:
            on_poll()
            status, result = await client.request("GET", f"/v1/commands/{cid}")
            require(status, 200, "read message receipt")
            if result.get("state") == "committed":
                return receipt_seq(result)
            if result.get("state") not in ("pending", "unknown"):
                raise ProbeError("message receipt did not confirm")
            await asyncio.sleep(poll_seconds)


async def verify(executable, root, args):
    text = "receipt-probe-crash-recovery"
    key = "receipt-probe-crash-key"
    async with run_server(executable, root, args) as (proc, address, samples):
        client = Client(address)
        try:
            if not args.shared_journal:
                await pause(client)
            status, reply = await client.request("POST", address.messages, {"text": text}, key)
            require(status, 202, "submit message")
            if reply.get("state") != "pending" or "durable" in reply:
                raise ProbeError("202 must be pending, not a durable acknowledgement")
            cid = command_id(reply)
            seq = await wait_receipt(client, cid, args.poll_ms / 1000, args.confirm_timeout)
        finally:
            client.close()
        if proc.returncode is not None:
            raise ProbeError("server exited before the controlled kill")
        exit_code = await kill(proc)
        if exit_code == 0:
            raise ProbeError("server did not report a forced, nonzero exit")

    async with run_server(executable, root, args) as (_, restarted, _):
        if restarted.session != address.session:
            raise ProbeError("same-directory restart selected a different session")
        client = Client(restarted)
        try:
            status, recovered = await client.request("GET", f"/v1/commands/{cid}")
            require(status, 200, "query recovered receipt before retry")
            if receipt_seq(recovered) != seq:
                raise ProbeError("recovered receipt changed sequence")
            status, retry = await client.request("POST", restarted.messages, {"text": text}, key)
            require(status, 202, "retry original request")
            if retry.get("replayed") is not True or command_id(retry) != cid or receipt_seq(retry) != seq:
                raise ProbeError("exact retry did not return the original durable receipt")
            status, _ = await client.request("POST", restarted.messages, {"text": text + "-changed"}, key)
            require(status, 409, "reject different payload for original key")
            status, history = await client.request("GET", restarted.messages)
            require(status, 200, "read recovered history")
            matches = [message["seq"] for message in history["messages"] if message.get("text") == text]
            if matches != [seq] or any(message.get("text") == text + "-changed" for message in history["messages"]):
                raise ProbeError("history did not contain exactly one original message")
        finally:
            client.close()
    if args.shared_journal and (not (root / "seg" / "session.wal").is_file() or
                                (root / "seg" / restarted.session).exists()):
        raise ProbeError("shared session wrote to an unexpected storage path")
    return {"mode": "verify", "session_store": address.session_store, "forced_exit_code": exit_code, "same_session": True,
            "lookup_before_retry": True, "original_command_id": cid, "original_seq": seq,
            "conflict_status": 409, "matching_history_rows": 1}


@dataclass
class Offer:
    index: int
    due: float
    start: float | None = None
    accepted: float | None = None
    confirmed: float | None = None
    status: int | None = None
    failure: str | None = None


def percentiles(seconds):
    values = sorted(value * 1000 for value in seconds)
    if not values:
        return None
    return {"samples": len(values), **{name: round(values[math.ceil(len(values) * p) - 1], 3)
            for name, p in (("p50", 0.5), ("p95", 0.95), ("p99", 0.99))}}


async def bench(executable, root, args):
    async with run_server(executable, root, args) as (proc, address, samples):
        if not args.shared_journal:
            setup = Client(address)
            try:
                await pause(setup)
            finally:
                setup.close()
        result = await drive_load(proc, address, args)
        if samples is not None:
            await asyncio.sleep(0.05)   # Allow the diagnostic log drain, outside the measured interval.
            if not samples["inbox"] or not samples["batches"]:
                raise ProbeError("server advertised timing but produced no inbox or batch samples")
            result["server_diagnostic_ms"] = {
                "inbox_wait_per_delivery": percentiles(us / 1_000_000 for us in samples["inbox"]),
                **{name: percentiles(row[i] / 1_000_000 for row in samples["batches"])
                   for i, name in enumerate(("writer_queue_per_batch", "write_and_group_sync_per_batch",
                                             "sync_to_publication_per_batch"))},
                "batch_events": sum(row[3] for row in samples["batches"]),
            }
        return result


async def drive_load(proc, address, args):
    loop = asyncio.get_running_loop()
    queue = asyncio.Queue(maxsize=args.queue)
    clients = [Client(address) for _ in range(args.workers)]
    ids = set()
    sequences = set()
    polls = 0
    peak = 0

    def count_poll():
        nonlocal polls
        polls += 1

    async def worker(client):
        try:
            while True:
                offer = await queue.get()
                if offer is None:
                    queue.task_done()
                    return
                offer.start = loop.time()
                key = f"probe-{offer.index}"
                text = key.ljust(args.bytes, "x")
                try:
                    offer.status, reply = await client.request("POST", address.messages, {"text": text}, key)
                    if offer.status != 202:
                        offer.failure = "service_rejected"
                        continue
                    offer.accepted = loop.time()
                    if reply.get("state") != "pending" or "durable" in reply or reply.get("replayed") is True:
                        raise ProbeError("new message did not return a provisional receipt")
                    cid = command_id(reply)
                    if cid in ids:
                        raise ProbeError("fresh offers returned the same command ID")
                    ids.add(cid)
                    seq = await wait_receipt(client, cid, args.poll_ms / 1000,
                                             args.confirm_timeout, count_poll)
                    if seq in sequences:
                        raise ProbeError("two confirmed receipts named the same sequence")
                    sequences.add(seq)
                    offer.confirmed = loop.time()
                except TimeoutError:
                    offer.failure = "confirm_timeout" if offer.accepted is not None else "post_unknown"
                except (ProbeError, OSError, EOFError):
                    offer.failure = "confirm_error" if offer.accepted is not None else "post_unknown"
                finally:
                    queue.task_done()
        finally:
            client.close()

    t0 = loop.time() + 0.05
    offers = []
    async with asyncio.TaskGroup() as group:
        for client in clients:
            group.create_task(worker(client))
        for i in range(args.requests):
            due = t0 + i / args.rate
            while (remaining := due - loop.time()) > 0:
                await asyncio.sleep(remaining)
            offer = Offer(i, due)
            offers.append(offer)
            try:
                queue.put_nowait(offer)
                peak = max(peak, queue.qsize())
            except asyncio.QueueFull:
                offer.failure = "client_queue_full"
        await queue.join()
        finish = loop.time()
        for _ in clients:
            await queue.put(None)
    if proc.returncode is not None:
        raise ProbeError("server exited during the load run")

    sent = [item for item in offers if item.start is not None]
    accepted = [item for item in sent if item.accepted is not None]
    confirmed = [item for item in accepted if item.confirmed is not None]
    failures = Counter(item.failure for item in offers if item.failure is not None)
    rejected = Counter(str(item.status) for item in sent if item.failure == "service_rejected")
    admitted_unconfirmed = len(accepted) - len(confirmed)
    if (len(offers) != len(sent) + failures["client_queue_full"] or
            len(sent) != len(accepted) + failures["post_unknown"] + failures["service_rejected"] or
            admitted_unconfirmed != failures["confirm_timeout"] + failures["confirm_error"] or
            len(confirmed) + sum(failures.values()) != len(offers)):
        raise ProbeError("load accounting mismatch")
    return {
        "mode": "bench", "sessions": 1, "offered_rate_per_s": args.rate,
        "autonomy": "not_configured" if address.session_store == "shared" else "paused",
        "receipt_dispatch": address.dispatch, "session_store": address.session_store,
        "timing_enabled": address.timing,
        "server_tick_ms": address.tick_ms, "server_coalesce_ms": address.coalesce_ms,
        "message_bytes": args.bytes, "workers": args.workers, "queue_limit": args.queue,
        "queue_peak": peak, "poll_ms": args.poll_ms, "confirm_timeout_s": args.confirm_timeout,
        "offered": len(offers), "post_attempted": len(sent), "accepted_202": len(accepted),
        "confirmed": len(confirmed), "accepted_unconfirmed": admitted_unconfirmed,
        "all_confirmed": len(confirmed) == len(offers), "failures": dict(failures),
        "rejected_by_http_status": dict(rejected), "confirmation_polls": polls,
        "tcp_connections": sum(client.connections for client in clients),
        "reused_requests": sum(client.reuses for client in clients),
        "elapsed_s": round(finish - t0, 3),
        "confirmed_per_s_including_drain": round(len(confirmed) / (finish - t0), 3),
        "scheduled_to_post_start_ms": percentiles(x.start - x.due for x in sent),
        "scheduled_to_202_ms": percentiles(x.accepted - x.due for x in accepted),
        "scheduled_to_observed_confirmation_ms": percentiles(x.confirmed - x.due for x in confirmed),
        "accepted_to_observed_confirmation_ms": percentiles(x.confirmed - x.accepted for x in confirmed),
    }


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--server", type=Path, required=True, help="built oly-server executable")
    parser.add_argument("--poll-ms", type=int, default=20)
    parser.add_argument("--confirm-timeout", type=int, default=5, help="seconds per accepted request")
    parser.add_argument("--dispatch", choices=("beat", "ready"), help="require this server dispatch mode")
    parser.add_argument("--shared-journal", action="store_true", help="require the shared session backend")
    parser.add_argument("--coalesce-ms", type=int, choices=range(21), metavar="0–20",
                        help="require this writer coalescing window, without changing sync policy")
    parser.add_argument("--timing", action="store_true", help="collect separate server-side diagnostics")
    modes = parser.add_subparsers(dest="mode", required=True)
    modes.add_parser("verify", help="force-exit and restart a disposable child")
    load = modes.add_parser("bench", help="measure a bounded open-loop load")
    load.add_argument("--requests", type=int, default=200)
    load.add_argument("--rate", type=int, default=40, help="offered requests per second")
    load.add_argument("--workers", type=int, default=16)
    load.add_argument("--queue", type=int, default=64)
    load.add_argument("--bytes", type=int, default=1024, help="UTF-8 bytes in each message text")
    load.add_argument("--require-all", action="store_true", help="fail if any offer did not confirm")
    args = parser.parse_args()
    if not 1 <= args.poll_ms <= 1000 or not 1 <= args.confirm_timeout <= 30:
        parser.error("poll interval must be 1–1000 ms and timeout 1–30 s")
    if args.mode == "bench" and not (1 <= args.requests <= 3000 and 1 <= args.rate <= 1000 and
            args.requests / args.rate <= 60 and 1 <= args.workers <= 64 and
            1 <= args.queue <= 128 and 16 <= args.bytes <= 4096):
        parser.error("bench limits: 1–3000 requests, 1–1000/s for at most 60 s, 1–64 workers, "
                     "1–128 queue slots, 16–4096 bytes per message")
    args.server = args.server.resolve()
    if not args.server.is_file() or args.server.name.lower() not in ("oly-server", "oly-server.exe"):
        parser.error("--server must name an existing oly-server executable")
    return args


def main():
    args = parse_args()
    try:
        with tempfile.TemporaryDirectory(prefix="oly-receipt-probe-") as temp:
            run = verify if args.mode == "verify" else bench
            result = asyncio.run(run(args.server, Path(temp).resolve(), args))
    except (ProbeError, OSError, TimeoutError, EOFError, KeyError, ValueError) as exc:
        print(f"receipt probe failed: {exc or type(exc).__name__}", file=sys.stderr)
        return 1
    result.update(platform=platform.platform(), logical_cpus=os.cpu_count(), python=platform.python_version())
    print(json.dumps(result, indent=2, sort_keys=True))
    return int(args.mode == "bench" and args.require_all and not result["all_confirmed"])


if __name__ == "__main__":
    sys.exit(main())
