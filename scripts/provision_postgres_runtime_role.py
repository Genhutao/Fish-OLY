#!/usr/bin/env python3
"""Provision a least-privilege PostgreSQL runtime group role (stdlib + psql).

Example (DSN is read from one environment variable, never passed to child argv):
  python scripts/provision_postgres_runtime_role.py --dsn-env OLY_PROVISION_DSN \
    --pg-bin "C:/Program Files/PostgreSQL/18/bin" --role oly_cell_runtime

The role is a NOLOGIN group: an operator must create/authenticate a separate
login role and grant membership in this group. The script creates no passwords,
does not create databases, and never prints DSNs, SQL errors, or row contents.
It requires the target database to contain the migration-40 OLY cell schema.
Runtime sessions receive SELECT/INSERT/UPDATE on operational tables, SELECT-only
access to schema_migrations and authority/provisioning tables, USAGE on the schema,
and EXECUTE on existing schema functions (including the SECURITY DEFINER
partition share-lock fence). DELETE is granted only on
oly_cell.world_owners (owner removal is guarded by its last-owner trigger),
oly_cell.budget_owners (budget owner removal is guarded by its last-owner
trigger), oly_cell.scene_presence (scene leave removes the presence row), and the
rebuildable memory projection tables (memory_search_docs, memory_search_terms,
memory_entities, memory_predicates, memory_index_meta). Memory candidate
revisions, overlays, legacy bindings, and command receipts are append-only
(SELECT/INSERT only, no UPDATE/DELETE); memory scope and head rows remain
SELECT/INSERT/UPDATE. Memory retention policy revisions and forget markers are
append-only (SELECT/INSERT only, no UPDATE/DELETE/TRUNCATE). F4 budget entries, command receipts, and role policies are
append-only (SELECT/INSERT only, no UPDATE/DELETE); budget periods, nodes,
reservations, and role grants stay SELECT/INSERT/UPDATE (role grants only update
for one-way revocation) and never receive DELETE. Escrow transfer entries live in
the append-only budget journal and need no additional table grants. F5 lineage cutpoints and command
receipts are append-only (SELECT/INSERT only, no UPDATE/DELETE); lineage sessions
and cut pins stay SELECT/INSERT/UPDATE (cut pins update only for one-time release)
and never receive DELETE. Persistent director states stay SELECT/INSERT/UPDATE; director
injections, recalls and command receipts are append-only (SELECT/INSERT only, no
UPDATE/DELETE) and all six director tables never receive DELETE. F5++ runtime turn
ledger and tick receipts are append-only as well (SELECT/INSERT only, no UPDATE/DELETE);
neither new director table ever receives DELETE. F5+++ consumption cursors stay
SELECT/INSERT/UPDATE without DELETE; director cursor command receipts and injection
recalls are append-only as well (SELECT/INSERT only, no UPDATE/DELETE); no director
table ever receives DELETE. F5++++ director memory translations stay SELECT/INSERT/UPDATE
without DELETE. F5++++++ autonomy run checkpoints stay SELECT/INSERT/UPDATE without
DELETE (revision CAS only; triggers reject DELETE/TRUNCATE). F5+++++ world batch receipts and per-session outcome rows are append-only
(SELECT/INSERT only, no UPDATE/DELETE/TRUNCATE); neither new batch table receives DELETE.
Entitlement
subscription, translation and role translation rows stay SELECT/INSERT/UPDATE (no
DELETE, guarded by state/order triggers); entitlement command receipts are append-only
(SELECT/INSERT only, and no entitlement table ever receives DELETE). Scene message
moderation events and retention policies are append-only (SELECT/INSERT only, no
UPDATE/DELETE/TRUNCATE); scene messages and scenes never receive DELETE. Legacy backlog drain command claims stay admin-read-only (SELECT only, no INSERT/UPDATE/DELETE/TRUNCATE). F5 timeline retention columns add no table grants. Cross-owner memory shares stay SELECT/INSERT/UPDATE without DELETE; dense memory embedding model-output records are append-only (SELECT/INSERT only); pinned memory context headers and items stay SELECT/INSERT plus expired-only GC DELETE without UPDATE (triggers enforce expiry and immutability). DDL, DELETE on other
tables, TRUNCATE, REFERENCES, TRIGGER,
role administration, and session_replication_role remain unavailable.
Re-run after future schema migrations add tables/functions. This is one layer of
database isolation, not a substitute for authentication, TLS, or backup/HA.
"""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from urllib.parse import unquote, urlsplit


class RoleError(Exception):
    pass


ROLE_RE = re.compile(r"[a-z][a-z0-9_]{0,62}")
ADMIN_READ_TABLES = (
    "schema_migrations",
    "partitions",
    "identity_issuers",
    "authority_provisions",
    "admission_account_commands",
    "admission_backlog_drain_commands",
)
MEMORY_APPEND_ONLY_TABLES = (
    "memory_revisions",
    "memory_overlays",
    "memory_legacy_bindings",
    "memory_commands",
    "memory_scope_retention_policies",
    "memory_forgets",
    "memory_embedding_records",
)
MEMORY_DELETE_TABLES = (
    "memory_search_docs",
    "memory_search_terms",
    "memory_entities",
    "memory_predicates",
    "memory_index_meta",
)
MEMORY_GC_DELETE_TABLES = (
    "memory_contexts",
    "memory_context_items",
)
BUDGET_APPEND_ONLY_TABLES = (
    "budget_entries",
    "budget_commands",
    "budget_roles",
)
TIMELINE_APPEND_ONLY_TABLES = (
    "lineage_cutpoints",
    "lineage_commands",
)
DIRECTOR_APPEND_ONLY_TABLES = (
    "director_injections",
    "director_recalls",
    "director_commands",
    "director_turns",
    "director_turn_commands",
    "director_cursor_commands",
    "director_injection_recalls",
    "director_batches",
    "director_batch_items",
)
ENTITLEMENT_APPEND_ONLY_TABLES = (
    "entitlement_commands",
)
SCENE_APPEND_ONLY_TABLES = (
    "scene_message_moderation_events",
    "scene_message_retention_policies",
)


def validate_role(value):
    if not isinstance(value, str) or not ROLE_RE.fullmatch(value) or value.startswith("pg_"):
        raise RoleError("role must match [a-z][a-z0-9_]{0,62} and not start with pg_")
    return value


def ident(value):
    return '"' + value.replace('"', '""') + '"'


def connection(dsn):
    """Parse an explicit URL; never emit query/options overrides or credentials."""
    try:
        u = urlsplit(dsn)
        database = unquote(u.path[1:])
        port = u.port
        if (u.scheme not in ("postgres", "postgresql") or not u.hostname or not port or
                u.query or u.fragment or u.path.count("/") != 1 or not database or
                not u.username):
            raise ValueError()
        values = dict(PGHOST=u.hostname, PGPORT=str(port), PGDATABASE=database,
                      PGUSER=unquote(u.username), PGPASSWORD=unquote(u.password or ""))
        if any("\x00" in v or "\n" in v or "\r" in v for v in values.values()):
            raise ValueError()
        return values
    except (ValueError, TypeError):
        raise RoleError("invalid explicit PostgreSQL DSN") from None


def environment(conn):
    env = {k: v for k, v in os.environ.items() if not k.upper().startswith("PG")}
    env = {k: v for k, v in env.items()
           if "postgresql://" not in v and "postgres://" not in v}
    env.update(conn)
    env.update(PGCONNECT_TIMEOUT="5", PGCLIENTENCODING="UTF8",
               PGOPTIONS="-c statement_timeout=120000 -c lock_timeout=5000 "
                         "-c timezone=UTC -c datestyle=ISO",
               PGPASSFILE=os.devnull)
    return env


def psql_path(pg_bin):
    root = Path(pg_bin)
    if not root.is_absolute():
        raise RoleError("--pg-bin must be an absolute directory")
    path = root / ("psql.exe" if os.name == "nt" else "psql")
    if not path.is_file():
        raise RoleError("missing PostgreSQL psql executable")
    return str(path.resolve())


def run_psql(psql, env, sql, ok=True):
    try:
        proc = subprocess.run([psql, "-X", "-q", "-A", "-t", "-v", "ON_ERROR_STOP=1",
                               "-d", env["PGDATABASE"]],
                              env=env, input=sql, capture_output=True, text=True,
                              encoding="utf-8", timeout=120)
    except (OSError, subprocess.SubprocessError):
        raise RoleError("psql execution failed (external details suppressed)") from None
    if not ok:
        return proc.returncode, proc.stdout
    if proc.returncode:
        # stderr may contain SQL, connection details, or credential echoes.
        raise RoleError(f"psql failed (exit {proc.returncode}; external details suppressed)")
    return proc.stdout


def provisioning_sql(role):
    validate_role(role)
    qrole = ident(role)
    admin = ", ".join("oly_cell." + ident(t) for t in ADMIN_READ_TABLES)
    append_only = ", ".join(
        "oly_cell." + ident(t)
        for t in MEMORY_APPEND_ONLY_TABLES + BUDGET_APPEND_ONLY_TABLES +
        TIMELINE_APPEND_ONLY_TABLES + DIRECTOR_APPEND_ONLY_TABLES +
        ENTITLEMENT_APPEND_ONLY_TABLES + SCENE_APPEND_ONLY_TABLES)
    memory_delete_grants = "\n".join(
        f"GRANT DELETE ON oly_cell.{ident(t)} TO {qrole};"
        for t in MEMORY_DELETE_TABLES)
    memory_gc_grants = "\n".join(
        f"GRANT DELETE ON oly_cell.{ident(t)} TO {qrole};\n"
        f"REVOKE UPDATE ON oly_cell.{ident(t)} FROM {qrole};"
        for t in MEMORY_GC_DELETE_TABLES)
    return f"""BEGIN;
DO $oly_role$
DECLARE
    target text := {role!r};
    existing record;
BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=40
                   AND candidate='0040_memory_contexts') THEN
        RAISE EXCEPTION 'role provisioning requires migration 40';
    END IF;
    SELECT rolsuper, rolcreatedb, rolcreaterole, rolcanlogin, rolreplication, rolbypassrls
      INTO existing FROM pg_roles WHERE rolname = target;
    IF FOUND THEN
        IF existing.rolsuper OR existing.rolcreatedb OR existing.rolcreaterole OR
           existing.rolcanlogin OR existing.rolreplication OR existing.rolbypassrls THEN
            RAISE EXCEPTION 'existing role is not a restricted NOLOGIN group role';
        END IF;
    ELSE
        EXECUTE format('CREATE ROLE %I NOLOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE '
                       'NOREPLICATION NOBYPASSRLS', target);
    END IF;
END $oly_role$;
REVOKE ALL ON SCHEMA oly_cell FROM PUBLIC;
REVOKE ALL ON ALL TABLES IN SCHEMA oly_cell FROM PUBLIC;
REVOKE ALL ON ALL SEQUENCES IN SCHEMA oly_cell FROM PUBLIC;
REVOKE ALL ON ALL FUNCTIONS IN SCHEMA oly_cell FROM PUBLIC;
REVOKE ALL ON SCHEMA oly_cell FROM {qrole};
REVOKE ALL ON ALL TABLES IN SCHEMA oly_cell FROM {qrole};
REVOKE ALL ON ALL SEQUENCES IN SCHEMA oly_cell FROM {qrole};
REVOKE ALL ON ALL FUNCTIONS IN SCHEMA oly_cell FROM {qrole};
GRANT USAGE ON SCHEMA oly_cell TO {qrole};
GRANT SELECT, INSERT, UPDATE ON ALL TABLES IN SCHEMA oly_cell TO {qrole};
REVOKE INSERT, UPDATE, DELETE, TRUNCATE, REFERENCES, TRIGGER ON {admin} FROM {qrole};
REVOKE DELETE, TRUNCATE, REFERENCES, TRIGGER
  ON ALL TABLES IN SCHEMA oly_cell FROM {qrole};
-- Owner memberships are insert/delete-only for the store; the world_owners guard
-- trigger still rejects removing the last owner. Budget owner removal uses the
-- same guarded pattern. Scene presence leave deletes its presence row; memory
-- derived projection tables are rebuildable. Memory authority evidence
-- (revisions/overlays/legacy bindings/command receipts) is append-only:
-- SELECT/INSERT only, never UPDATE/DELETE. Scope/head rows stay mutable. F4
-- budget entries, command receipts, and role policy rows are likewise append-only,
-- while budget periods/nodes/reservations/role grants stay mutable without DELETE.
-- F5 lineage cutpoints and command receipts are append-only; lineage sessions and
-- cut pins stay mutable (cut pins only update for one-time release) without DELETE.
-- Persistent director injections/recalls/command receipts and the F5++ runtime turn
-- ledger/tick receipts are append-only; director states stay mutable without DELETE.
-- F5+++ cursor command receipts and injection recalls are append-only as well;
-- director consumption cursors stay mutable without DELETE.
-- F5++++ director memory translations stay SELECT/INSERT/UPDATE without DELETE.
-- F5++++++ autonomy run checkpoints stay SELECT/INSERT/UPDATE without DELETE.
-- F5+++++ director batch receipts and per-session outcome rows are append-only.
-- Entitlement subscriptions/translations/role
-- translations stay SELECT/INSERT/UPDATE without DELETE; entitlement command receipts
-- are append-only. Scene message moderation events and retention policies are
-- append-only (SELECT/INSERT only) with no DELETE grant on any scene table.
-- Memory retention policy revisions and forget markers are append-only with
-- no UPDATE/DELETE grant on any memory evidence table.
REVOKE UPDATE ON {append_only} FROM {qrole};
GRANT DELETE ON oly_cell.world_owners TO {qrole};
GRANT DELETE ON oly_cell.budget_owners TO {qrole};
GRANT DELETE ON oly_cell.scene_presence TO {qrole};
{memory_delete_grants}
{memory_gc_grants}
REVOKE CREATE ON SCHEMA oly_cell FROM {qrole};
GRANT EXECUTE ON ALL FUNCTIONS IN SCHEMA oly_cell TO {qrole};
GRANT USAGE, SELECT ON ALL SEQUENCES IN SCHEMA oly_cell TO {qrole};
COMMIT;
"""


def provision(dsn, pg_bin, role):
    validate_role(role)
    conn = connection(dsn)
    psql = psql_path(pg_bin)
    script = provisioning_sql(role)
    run_psql(psql, environment(conn), script)
    return {"status": "provisioned", "role": role,
            "read_only_tables": list(ADMIN_READ_TABLES)}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dsn-env", required=True)
    parser.add_argument("--pg-bin", required=True)
    parser.add_argument("--role", default="oly_cell_runtime")
    args = parser.parse_args(argv)
    try:
        validate_role(args.role)
        dsn = os.environ.get(args.dsn_env)
        if not dsn:
            raise RoleError("DSN environment variable is missing or empty")
        result = provision(dsn, args.pg_bin, args.role)
    except RoleError as exc:
        print("error: " + str(exc), file=sys.stderr)
        return 2
    print(json.dumps(result, ensure_ascii=False, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
