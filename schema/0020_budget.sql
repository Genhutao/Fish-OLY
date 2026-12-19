-- Candidate migration 0020_budget, PostgreSQL 17+.
--
-- F4 tenant budget accounting and governance. A budget ledger is addressed by
-- (tenant_id, unit) and split into explicitly numbered periods. Inside one period the
-- ledger is a top-down allocation tree of tenant/world/principal/partition nodes, so a
-- tenant root, world sub-accounts and hot leaf accounts never share one row. Authority
-- is split into:
--   * `budget_periods` / `budget_nodes`  mutable authoritative heads, updated only
--     inside a row-lock transaction; every head change appends one immutable journal
--     entry so the mutable totals are always reconcilable from entries.
--   * `budget_entries` immutable append-only journal. One entry records the node, kind,
--     amount, the four explicit deltas and the four post-change snapshots plus the
--     signed command identity, full 32-byte request digest and actor. The store must
--     update the node row first and then insert the entry, because the insert trigger
--     requires the snapshot to equal the current node row exactly.
--   * `budget_reservations` in-flight consumer reservations. reserved -> settled or
--     reserved -> released exactly once; final rows are frozen. Expiry never
--     auto-releases (an upstream effect may already exist), only an explicit
--     settle/release does.
--   * `budget_commands` immutable idempotent command receipts (same command + same
--     digest replays the original result; a different digest is an identity conflict).
--   * `budget_owners`, immutable `budget_roles` revisions and `budget_role_grants`
--     resource-level governance. Owners implicitly hold every defined budget
--     permission and the last owner cannot be removed. Grants pin the exact
--     (role_name, role_revision) they were issued against, and delegation is bounded by
--     parent depth/expiry; revocation is one-way.
-- Triggers backstop direct SQL: period state machine and revision monotonicity, node
-- tree/kind matrix, entry snapshot consistency and immutability, reservation one-shot
-- finalization, immutable receipts/roles/owners, one-way grant revocation, and a
-- TRUNCATE guard on every table (TRUNCATE bypasses row triggers). Additive only:
-- existing migrations, streams and rows are untouched; 0001-0019 are not modified.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=19
                   AND candidate='0019_memory_scopes') THEN
        RAISE EXCEPTION 'budget requires migration 0019';
    END IF;
END $$;

-- Tenant budget permission bits (mirrors oly::budget::id.hpp; owner is implicit):
--     read           = 1::bigint << 0    (0x0000000000000001)
--     allocate       = 1::bigint << 8    (0x0000000000000100)
--     spend          = 1::bigint << 9    (0x0000000000000200)
--     manage_periods = 1::bigint << 10   (0x0000000000000400)
--     manage_grants  = 1::bigint << 11   (0x0000000000000800)
--     manage_owners  = 1::bigint << 12   (0x0000000000001000)
-- The mask is written expanded inside every CHECK below so the accepted vocabulary is
-- visible in the constraint itself; bit62/63 and every undefined bit are rejected.

-- Explicit accounting period. (tenant_id, unit, period_no) addresses the period and
-- [starts_at_ms, ends_at_ms) is a half-open wall-clock window. Identity/time fields and
-- created_at_ms are fixed; state may only move open -> closing -> closed and a closed
-- row is immutable. carry_in_amount is written once by the previous period's close
-- (carryover), so it stays mutable together with closed_at_ms and revision.
CREATE TABLE oly_cell.budget_periods (
    tenant_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL
        CHECK (unit ~ '^[a-z0-9][a-z0-9_.-]{0,63}$'),
    period_no bigint NOT NULL CHECK (period_no >= 0),
    period_id oly_cell.id16 NOT NULL,
    starts_at_ms bigint NOT NULL CHECK (starts_at_ms >= 0),
    ends_at_ms bigint NOT NULL CHECK (ends_at_ms > starts_at_ms),
    state text COLLATE "C" NOT NULL DEFAULT 'open'
        CHECK (state IN ('open', 'closing', 'closed')),
    carryover_policy text COLLATE "C" NOT NULL
        CHECK (carryover_policy IN ('none', 'carry')),
    carry_in_amount bigint NOT NULL DEFAULT 0 CHECK (carry_in_amount >= 0),
    revision bigint NOT NULL DEFAULT 1 CHECK (revision > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    closed_at_ms bigint,
    PRIMARY KEY (tenant_id, unit, period_no),
    UNIQUE (period_id),
    CHECK ((state = 'closed') = (closed_at_ms IS NOT NULL))
);
COMMENT ON TABLE oly_cell.budget_periods IS
    'F4 authoritative scope head: one explicit accounting period per (tenant, unit, '
    'period_no). state runs open -> closing -> closed only; closed rows are immutable.';
CREATE INDEX budget_periods_recent
    ON oly_cell.budget_periods(tenant_id, unit, period_no DESC);

-- Mutable authoritative allocation node. Exactly one 'tenant' root per
-- (tenant, unit, period_no); every other node names exactly one referenced resource
-- and must have a parent inside the same period. The stored totals always satisfy
-- allocated_out + consumed + reserved <= limit_amount (numeric cast avoids bigint
-- overflow while comparing). kinds/columns are cross-checked so a kind can never carry
-- a foreign reference that belongs to another kind. The unique partial indexes below
-- make "one node per address and period" a construction invariant.
CREATE TABLE oly_cell.budget_nodes (
    node_id oly_cell.id16 NOT NULL,
    tenant_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL,
    period_no bigint NOT NULL CHECK (period_no >= 0),
    kind text COLLATE "C" NOT NULL
        CHECK (kind IN ('tenant', 'world', 'principal', 'partition')),
    parent_node_id oly_cell.id16,
    world_id oly_cell.id16,
    principal_id oly_cell.id16,
    partition_id integer CHECK (partition_id >= 0),
    limit_amount bigint NOT NULL DEFAULT 0 CHECK (limit_amount >= 0),
    allocated_out bigint NOT NULL DEFAULT 0 CHECK (allocated_out >= 0),
    consumed bigint NOT NULL DEFAULT 0 CHECK (consumed >= 0),
    reserved bigint NOT NULL DEFAULT 0 CHECK (reserved >= 0),
    revision bigint NOT NULL DEFAULT 1 CHECK (revision > 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= 0),
    PRIMARY KEY (tenant_id, unit, period_no, node_id),
    UNIQUE (node_id),
    FOREIGN KEY (tenant_id, unit, period_no)
        REFERENCES oly_cell.budget_periods(tenant_id, unit, period_no)
        ON DELETE RESTRICT,
    FOREIGN KEY (tenant_id, unit, period_no, parent_node_id)
        REFERENCES oly_cell.budget_nodes(tenant_id, unit, period_no, node_id)
        ON DELETE RESTRICT,
    CHECK ((allocated_out::numeric + consumed::numeric + reserved::numeric)
           <= limit_amount::numeric),
    CHECK ((kind = 'tenant') = (parent_node_id IS NULL)),
    CHECK ((kind = 'world') = (world_id IS NOT NULL)),
    CHECK ((kind = 'principal') = (principal_id IS NOT NULL)),
    CHECK ((kind = 'partition') = (partition_id IS NOT NULL))
);
COMMENT ON TABLE oly_cell.budget_nodes IS
    'F4 authoritative mutable budget tree head: one tenant root plus world/principal/'
    'partition sub-accounts per period. Totals are only changed under row locks and are '
    'journaled into immutable budget_entries.';
CREATE UNIQUE INDEX budget_nodes_tenant_root
    ON oly_cell.budget_nodes(tenant_id, unit, period_no)
    WHERE kind = 'tenant';
CREATE UNIQUE INDEX budget_nodes_world_address
    ON oly_cell.budget_nodes(tenant_id, unit, period_no, world_id)
    WHERE kind = 'world';
CREATE UNIQUE INDEX budget_nodes_principal_address
    ON oly_cell.budget_nodes(tenant_id, unit, period_no, principal_id)
    WHERE kind = 'principal';
CREATE UNIQUE INDEX budget_nodes_partition_address
    ON oly_cell.budget_nodes(tenant_id, unit, period_no, partition_id)
    WHERE kind = 'partition';
CREATE INDEX budget_nodes_parent
    ON oly_cell.budget_nodes(parent_node_id);
CREATE INDEX budget_nodes_period_kind
    ON oly_cell.budget_nodes(tenant_id, unit, period_no, kind, node_id);

-- Immutable append-only journal: every head change writes exactly one row recording the
-- deltas and the exact post-change snapshot. The insert trigger rejects a journal row
-- whose snapshot does not equal the current node row, so the store must update the node
-- first and insert the entry afterwards in the same transaction. journal rows are never
-- updated, deleted or truncated; usage/reconciliation is derived from them and must
-- report disagreement instead of rewriting the journal.
CREATE TABLE oly_cell.budget_entries (
    entry_id oly_cell.id16 NOT NULL,
    tenant_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL,
    period_no bigint NOT NULL CHECK (period_no >= 0),
    node_id oly_cell.id16 NOT NULL,
    kind text COLLATE "C" NOT NULL
        CHECK (kind IN ('grant', 'allocate', 'reclaim', 'reserve', 'release',
                        'settle', 'carry_out', 'carry_in', 'downgrade', 'forfeit')),
    amount bigint NOT NULL CHECK (amount >= 0),
    limit_delta bigint NOT NULL,
    allocated_out_delta bigint NOT NULL,
    consumed_delta bigint NOT NULL,
    reserved_delta bigint NOT NULL,
    limit_after bigint NOT NULL CHECK (limit_after >= 0),
    allocated_after bigint NOT NULL CHECK (allocated_after >= 0),
    consumed_after bigint NOT NULL CHECK (consumed_after >= 0),
    reserved_after bigint NOT NULL CHECK (reserved_after >= 0),
    command_id oly_cell.id16 NOT NULL,
    request_digest bytea NOT NULL CHECK (octet_length(request_digest) = 32),
    actor_id oly_cell.id16 NOT NULL,
    at_ms bigint NOT NULL CHECK (at_ms >= 0),
    PRIMARY KEY (entry_id),
    UNIQUE (entry_id),
    FOREIGN KEY (tenant_id, unit, period_no, node_id)
        REFERENCES oly_cell.budget_nodes(tenant_id, unit, period_no, node_id)
        ON DELETE RESTRICT
);
COMMENT ON TABLE oly_cell.budget_entries IS
    'F4 immutable budget journal: deltas plus post-change snapshots for every node head '
    'change. Append-only; UPDATE/DELETE/TRUNCATE are rejected by triggers.';
CREATE INDEX budget_entries_recent
    ON oly_cell.budget_entries(tenant_id, unit, period_no, at_ms, entry_id);
CREATE INDEX budget_entries_node
    ON oly_cell.budget_entries(tenant_id, unit, period_no, node_id, at_ms, entry_id);

-- In-flight consumer reservation on one node. The unique (tenant_id, command_id) key is
-- the idempotency anchor: same command + same digest replays the original reservation, a
-- different digest is an identity conflict detected by the store. Final transition is
-- one-shot (reserved -> settled | released); settles record the actual consumed amount,
-- releases leave settled_amount NULL. expires_at_ms is informational only and never
-- auto-releases.
CREATE TABLE oly_cell.budget_reservations (
    reservation_id oly_cell.id16 NOT NULL,
    tenant_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL,
    period_no bigint NOT NULL CHECK (period_no >= 0),
    node_id oly_cell.id16 NOT NULL,
    amount bigint NOT NULL CHECK (amount > 0),
    settled_amount bigint
        CHECK (settled_amount IS NULL
               OR (settled_amount >= 0 AND settled_amount <= amount)),
    state text COLLATE "C" NOT NULL
        CHECK (state IN ('reserved', 'settled', 'released')),
    command_id oly_cell.id16 NOT NULL,
    request_digest bytea NOT NULL CHECK (octet_length(request_digest) = 32),
    actor_id oly_cell.id16 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= 0),
    expires_at_ms bigint
        CHECK (expires_at_ms IS NULL OR expires_at_ms >= created_at_ms),
    PRIMARY KEY (reservation_id),
    UNIQUE (tenant_id, command_id),
    FOREIGN KEY (tenant_id, unit, period_no, node_id)
        REFERENCES oly_cell.budget_nodes(tenant_id, unit, period_no, node_id)
        ON DELETE RESTRICT,
    CHECK ((state = 'settled') = (settled_amount IS NOT NULL))
);
COMMENT ON TABLE oly_cell.budget_reservations IS
    'F4 resumable reservations: reserved -> settled|released exactly once; final rows '
    'are frozen and never deleted. Expiry requires an explicit settle/release.';
CREATE INDEX budget_reservations_period
    ON oly_cell.budget_reservations(tenant_id, unit, period_no, state,
                                    reservation_id);
CREATE INDEX budget_reservations_node
    ON oly_cell.budget_reservations(node_id, state);

-- Immutable idempotent command receipt. result_kind/result_id snapshot the committed
-- outcome so a same-command/same-digest retry answers without re-reading mutable heads.
CREATE TABLE oly_cell.budget_commands (
    tenant_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL CHECK (length(action) > 0),
    request_digest bytea NOT NULL CHECK (octet_length(request_digest) = 32),
    result_kind text COLLATE "C" NOT NULL,
    result_id oly_cell.id16,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, command_id)
);
COMMENT ON TABLE oly_cell.budget_commands IS
    'F4 immutable idempotent command receipts (tenant, command) -> committed outcome. '
    'UPDATE/DELETE/TRUNCATE are rejected.';

-- Tenant budget owners implicitly hold every defined budget permission. Membership rows
-- are insert/delete-only; the triggers reject removing the last owner of a tenant.
CREATE TABLE oly_cell.budget_owners (
    tenant_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    added_by oly_cell.id16 NOT NULL,
    added_at_ms bigint NOT NULL CHECK (added_at_ms >= 0),
    PRIMARY KEY (tenant_id, principal_id)
);
COMMENT ON TABLE oly_cell.budget_owners IS
    'F4 tenant budget owners; owner holds every defined budget permission implicitly and '
    'the last owner can never be removed.';

-- Immutable role policy revisions. Publishing a change inserts revision = current
-- MAX(revision) + 1; existing revisions are never rewritten, and grants pin the exact
-- revision they were issued against. 'owner' stays reserved because ownership is
-- implicit. Permissions must be non-zero and inside the expanded mask above.
CREATE TABLE oly_cell.budget_roles (
    tenant_id oly_cell.id16 NOT NULL,
    role_name text COLLATE "C" NOT NULL
        CHECK (role_name ~ '^[a-z][a-z0-9_.-]{0,63}$' AND role_name <> 'owner'),
    revision bigint NOT NULL CHECK (revision > 0),
    permissions bigint NOT NULL
        CHECK (permissions <> 0
               AND (permissions & ~(1::bigint | (1::bigint << 8) | (1::bigint << 9)
                                    | (1::bigint << 10) | (1::bigint << 11)
                                    | (1::bigint << 12))) = 0),
    max_delegation_depth smallint NOT NULL
        CHECK (max_delegation_depth BETWEEN 0 AND 8),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, role_name, revision)
);
COMMENT ON TABLE oly_cell.budget_roles IS
    'F4 immutable budget role policy revisions; only revision = previous max + 1 may be '
    'appended. UPDATE/DELETE/TRUNCATE are rejected.';

-- Resource-level grant. It pins (role_name, role_revision) so later policy revisions do
-- not silently rewrite issued grants, carries optional extra permissions, and may be a
-- delegated grant: parent_grant_id records the chain, depth/remaining_depth bound it to
-- <= 8, and the child expiry may not outlive the parent. revoked_at_ms is one-way
-- (NULL -> timestamp) and revocation of a parent must also revoke all descendants in the
-- same transaction (deferred constraint trigger).
CREATE TABLE oly_cell.budget_role_grants (
    grant_id oly_cell.id16 NOT NULL,
    tenant_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    role_name text COLLATE "C" NOT NULL,
    role_revision bigint NOT NULL CHECK (role_revision > 0),
    extra_permissions bigint NOT NULL DEFAULT 0
        CHECK (extra_permissions >= 0
               AND (extra_permissions & ~(1::bigint | (1::bigint << 8)
                                          | (1::bigint << 9) | (1::bigint << 10)
                                          | (1::bigint << 11) | (1::bigint << 12))) = 0),
    parent_grant_id oly_cell.id16,
    depth smallint NOT NULL CHECK (depth BETWEEN 0 AND 8),
    remaining_depth smallint NOT NULL CHECK (remaining_depth BETWEEN 0 AND 8),
    issuer_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    issued_at_ms bigint NOT NULL CHECK (issued_at_ms >= 0),
    expires_at_ms bigint
        CHECK (expires_at_ms IS NULL OR expires_at_ms > issued_at_ms),
    revoked_at_ms bigint
        CHECK (revoked_at_ms IS NULL OR revoked_at_ms >= issued_at_ms),
    PRIMARY KEY (grant_id),
    UNIQUE (tenant_id, grant_id),
    FOREIGN KEY (tenant_id, role_name, role_revision)
        REFERENCES oly_cell.budget_roles(tenant_id, role_name, revision),
    FOREIGN KEY (tenant_id, parent_grant_id)
        REFERENCES oly_cell.budget_role_grants(tenant_id, grant_id)
        DEFERRABLE INITIALLY DEFERRED,
    CHECK ((parent_grant_id IS NULL) = (depth = 0))
);
COMMENT ON TABLE oly_cell.budget_role_grants IS
    'F4 resource-level budget grants pinning an immutable role revision. Delegation is '
    'bounded (depth/remaining_depth <= 8, child expiry <= parent expiry) and revocation '
    'is one-way; DELETE/TRUNCATE are rejected.';
CREATE INDEX budget_role_grants_principal
    ON oly_cell.budget_role_grants(tenant_id, principal_id, issued_at_ms, grant_id);
CREATE INDEX budget_role_grants_role
    ON oly_cell.budget_role_grants(tenant_id, role_name, role_revision);

-- Period state machine and revision guard ---------------------------------

-- Insert starts a period in 'open'. Updates keep the addressing/time identity fixed,
-- require revision = old + 1, reject any change to a closed row, and allow only
-- open -> closing -> closed (no rollback, no level skipping). A period may be updated
-- with an unchanged state only to install carry_in_amount from the previous close.
CREATE FUNCTION oly_cell.guard_budget_period() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'INSERT' THEN
        IF NEW.state <> 'open' THEN
            RAISE EXCEPTION 'budget.period_state_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF OLD.state = 'closed' THEN
        RAISE EXCEPTION 'budget.period_closed';
    END IF;
    IF (NEW.tenant_id, NEW.unit, NEW.period_no, NEW.period_id,
        NEW.starts_at_ms, NEW.ends_at_ms, NEW.created_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.unit, OLD.period_no, OLD.period_id,
        OLD.starts_at_ms, OLD.ends_at_ms, OLD.created_at_ms) THEN
        RAISE EXCEPTION 'budget.period_immutable';
    END IF;
    IF NEW.revision <> OLD.revision + 1 THEN
        RAISE EXCEPTION 'budget.period_revision_invalid';
    END IF;
    IF NEW.state IS DISTINCT FROM OLD.state AND NOT (
        (OLD.state = 'open' AND NEW.state = 'closing')
        OR (OLD.state = 'closing' AND NEW.state = 'closed')) THEN
        RAISE EXCEPTION 'budget.period_transition_denied';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER budget_periods_guard
    BEFORE INSERT OR UPDATE ON oly_cell.budget_periods
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_period();

-- Node tree/kind matrix and revision guard --------------------------------

-- Addressing and provenance columns are fixed after creation; only totals, revision and
-- updated_at_ms may move. Every inserted/updated child must resolve a parent inside the
-- same (tenant, unit, period_no) and the parent kind matrix must allow it:
--   tenant -> {world, principal, partition}
--   world  -> {principal, partition}
-- A principal/partition leaf can never have children (both parents would be rejected).
CREATE FUNCTION oly_cell.guard_budget_node() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    parent_kind text;
BEGIN
    IF TG_OP = 'UPDATE' THEN
        IF (NEW.tenant_id, NEW.unit, NEW.period_no, NEW.node_id, NEW.kind,
            NEW.parent_node_id, NEW.world_id, NEW.principal_id, NEW.partition_id,
            NEW.created_at_ms)
           IS DISTINCT FROM
           (OLD.tenant_id, OLD.unit, OLD.period_no, OLD.node_id, OLD.kind,
            OLD.parent_node_id, OLD.world_id, OLD.principal_id, OLD.partition_id,
            OLD.created_at_ms) THEN
            RAISE EXCEPTION 'budget.node_immutable';
        END IF;
        IF NEW.revision <> OLD.revision + 1 THEN
            RAISE EXCEPTION 'budget.node_revision_invalid';
        END IF;
    END IF;
    IF NEW.parent_node_id IS NOT NULL THEN
        SELECT kind INTO parent_kind FROM oly_cell.budget_nodes
            WHERE tenant_id = NEW.tenant_id
              AND unit = NEW.unit
              AND period_no = NEW.period_no
              AND node_id = NEW.parent_node_id;
        IF NOT FOUND THEN
            RAISE EXCEPTION 'budget.node_parent_missing';
        END IF;
        IF NOT ((parent_kind = 'tenant'
                 AND NEW.kind IN ('world', 'principal', 'partition'))
                OR (parent_kind = 'world'
                    AND NEW.kind IN ('principal', 'partition'))) THEN
            RAISE EXCEPTION 'budget.node_parent_invalid';
        END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER budget_nodes_guard
    BEFORE INSERT OR UPDATE ON oly_cell.budget_nodes
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_node();

-- Immutable journal entries -----------------------------------------------

-- The store updates the node head first and then appends the journal entry: the four
-- *_after snapshots must equal the current budget_nodes row exactly, otherwise the
-- journal and head would disagree and reconciliation would be poisoned. The available
-- amount is re-checked in numeric space so bigint overflow cannot hide a negative
-- remainder on either side of the comparison.
CREATE FUNCTION oly_cell.guard_budget_entry_insert() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    node oly_cell.budget_nodes%ROWTYPE;
BEGIN
    SELECT * INTO node FROM oly_cell.budget_nodes
        WHERE tenant_id = NEW.tenant_id
          AND unit = NEW.unit
          AND period_no = NEW.period_no
          AND node_id = NEW.node_id;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'budget.entry_node_missing';
    END IF;
    IF NEW.limit_after <> node.limit_amount
       OR NEW.allocated_after <> node.allocated_out
       OR NEW.consumed_after <> node.consumed
       OR NEW.reserved_after <> node.reserved THEN
        RAISE EXCEPTION 'budget.entry_snapshot_mismatch';
    END IF;
    IF (NEW.allocated_after::numeric + NEW.consumed_after::numeric
        + NEW.reserved_after::numeric) > NEW.limit_after::numeric THEN
        RAISE EXCEPTION 'budget.entry_totals_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER budget_entries_insert_guard
    BEFORE INSERT ON oly_cell.budget_entries
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_entry_insert();

CREATE FUNCTION oly_cell.guard_budget_entry_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'budget.entry_immutable';
END $$;
CREATE TRIGGER budget_entries_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.budget_entries
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_entry_immutable();

-- Reservation one-shot finalization ---------------------------------------

-- A reservation only moves reserved -> settled or reserved -> released. Its identity,
-- amount, command/digest, actor, creation time and expiry are fixed; settled_amount may
-- be set (settled) or stay NULL (released), and updated_at_ms tracks the transition.
-- Final rows are frozen and reservation rows are never deleted.
CREATE FUNCTION oly_cell.guard_budget_reservation() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'budget.reservation_immutable';
    END IF;
    IF (NEW.reservation_id, NEW.tenant_id, NEW.unit, NEW.period_no, NEW.node_id,
        NEW.amount, NEW.command_id, NEW.request_digest, NEW.actor_id,
        NEW.created_at_ms, NEW.expires_at_ms)
       IS DISTINCT FROM
       (OLD.reservation_id, OLD.tenant_id, OLD.unit, OLD.period_no, OLD.node_id,
        OLD.amount, OLD.command_id, OLD.request_digest, OLD.actor_id,
        OLD.created_at_ms, OLD.expires_at_ms) THEN
        RAISE EXCEPTION 'budget.reservation_immutable';
    END IF;
    IF OLD.state <> 'reserved' THEN
        RAISE EXCEPTION 'budget.reservation_final';
    END IF;
    IF NEW.state NOT IN ('settled', 'released') THEN
        RAISE EXCEPTION 'budget.reservation_transition_denied';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER budget_reservations_guard
    BEFORE UPDATE OR DELETE ON oly_cell.budget_reservations
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_reservation();

-- Immutable command receipts ----------------------------------------------

CREATE FUNCTION oly_cell.guard_budget_command_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'budget.command_immutable';
END $$;
CREATE TRIGGER budget_commands_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.budget_commands
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_command_immutable();

-- Last owner protection ---------------------------------------------------

-- Owner membership rows are insert/delete-only. Removing an owner must leave at least
-- one owner for the tenant. The remaining owner rows are locked in principal order
-- first so concurrent removals serialize instead of both observing a survivor; the
-- deferred trigger re-checks at transaction end because row triggers share one
-- statement snapshot and cannot see another row deleted by the same multi-row DELETE.
CREATE FUNCTION oly_cell.guard_budget_owner() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'UPDATE' THEN
        RAISE EXCEPTION 'budget.owner_immutable';
    END IF;
    PERFORM 1 FROM oly_cell.budget_owners
        WHERE tenant_id = OLD.tenant_id
          AND principal_id <> OLD.principal_id
        ORDER BY principal_id
        FOR UPDATE;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'budget.last_owner';
    END IF;
    RETURN OLD;
END $$;
CREATE TRIGGER budget_owners_guard
    BEFORE UPDATE OR DELETE ON oly_cell.budget_owners
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_owner();

CREATE FUNCTION oly_cell.guard_budget_owner_at_commit() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF NOT EXISTS (
        SELECT 1 FROM oly_cell.budget_owners
        WHERE tenant_id = OLD.tenant_id
    ) THEN
        RAISE EXCEPTION 'budget.last_owner';
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER budget_owners_last_commit_guard
    AFTER DELETE ON oly_cell.budget_owners
    DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
    EXECUTE FUNCTION oly_cell.guard_budget_owner_at_commit();

-- Immutable role revisions ------------------------------------------------

-- Role policy rows are append-only: revision must be the current MAX(revision) + 1 for
-- that (tenant, role_name), so the first published revision is 1 and no revision is
-- ever rewritten or deleted.
CREATE FUNCTION oly_cell.guard_budget_role_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'budget.role_immutable';
END $$;
CREATE TRIGGER budget_roles_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.budget_roles
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_role_immutable();

CREATE FUNCTION oly_cell.guard_budget_role_insert() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    expected bigint;
BEGIN
    SELECT COALESCE(MAX(revision), 0) + 1 INTO expected
        FROM oly_cell.budget_roles
        WHERE tenant_id = NEW.tenant_id AND role_name = NEW.role_name;
    IF NEW.revision <> expected THEN
        RAISE EXCEPTION 'budget.role_revision_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER budget_roles_insert_guard
    BEFORE INSERT ON oly_cell.budget_roles
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_role_insert();

-- One-way grant revocation and bounded delegation -------------------------

-- Only revoked_at_ms may move, and only once from NULL to a timestamp (no un-revoking,
-- no term rewriting, no delete; history is retained).
CREATE FUNCTION oly_cell.guard_budget_role_grant() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'budget.grant_immutable';
    END IF;
    IF (NEW.tenant_id, NEW.grant_id, NEW.principal_id, NEW.role_name,
        NEW.role_revision, NEW.extra_permissions, NEW.parent_grant_id, NEW.depth,
        NEW.remaining_depth, NEW.issuer_id, NEW.command_id, NEW.issued_at_ms,
        NEW.expires_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.grant_id, OLD.principal_id, OLD.role_name,
        OLD.role_revision, OLD.extra_permissions, OLD.parent_grant_id, OLD.depth,
        OLD.remaining_depth, OLD.issuer_id, OLD.command_id, OLD.issued_at_ms,
        OLD.expires_at_ms) THEN
        RAISE EXCEPTION 'budget.grant_immutable';
    END IF;
    IF OLD.revoked_at_ms IS NOT NULL THEN
        IF NEW.revoked_at_ms IS DISTINCT FROM OLD.revoked_at_ms THEN
            RAISE EXCEPTION 'budget.grant_immutable';
        END IF;
    ELSIF NEW.revoked_at_ms IS NULL THEN
        RAISE EXCEPTION 'budget.grant_immutable';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER budget_role_grants_guard
    BEFORE UPDATE OR DELETE ON oly_cell.budget_role_grants
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_role_grant();

-- Delegation bounds: a root grant has no parent and depth zero; a delegated grant must
-- reference an unrevoked parent in the same tenant with remaining depth, be exactly one
-- level deeper, consume at least one remaining depth and never expire later than its
-- parent.
CREATE FUNCTION oly_cell.guard_budget_role_grant_insert() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    parent oly_cell.budget_role_grants;
BEGIN
    IF NEW.parent_grant_id IS NULL THEN
        IF NEW.depth <> 0 THEN
            RAISE EXCEPTION 'budget.grant_parent_invalid';
        END IF;
        RETURN NEW;
    END IF;
    SELECT * INTO parent FROM oly_cell.budget_role_grants
        WHERE tenant_id = NEW.tenant_id AND grant_id = NEW.parent_grant_id;
    IF NOT FOUND
       OR parent.revoked_at_ms IS NOT NULL
       OR parent.remaining_depth <= 0
       OR NEW.depth <> parent.depth + 1
       OR NEW.remaining_depth > parent.remaining_depth - 1
       OR (parent.expires_at_ms IS NOT NULL
           AND (NEW.expires_at_ms IS NULL
                OR NEW.expires_at_ms > parent.expires_at_ms)) THEN
        RAISE EXCEPTION 'budget.grant_parent_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER budget_role_grants_insert_guard
    BEFORE INSERT ON oly_cell.budget_role_grants
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_budget_role_grant_insert();

-- Revoking a parent must not leave active descendants behind. The store performs the
-- recursive revocation in the same commit; this deferred check backstops direct SQL that
-- revokes only the parent.
CREATE FUNCTION oly_cell.guard_budget_role_grant_cascade() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF OLD.revoked_at_ms IS NULL AND NEW.revoked_at_ms IS NOT NULL THEN
        IF EXISTS (
            WITH RECURSIVE descendants AS (
                SELECT g.grant_id FROM oly_cell.budget_role_grants g
                    WHERE g.tenant_id = NEW.tenant_id
                      AND g.parent_grant_id = NEW.grant_id
                UNION ALL
                SELECT g.grant_id FROM oly_cell.budget_role_grants g
                    JOIN descendants d ON g.parent_grant_id = d.grant_id
                    WHERE g.tenant_id = NEW.tenant_id
            )
            SELECT 1 FROM oly_cell.budget_role_grants g
                JOIN descendants d ON g.grant_id = d.grant_id
                WHERE g.revoked_at_ms IS NULL
        ) THEN
            RAISE EXCEPTION 'budget.grant_cascade_required';
        END IF;
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER budget_role_grants_cascade_guard
    AFTER UPDATE ON oly_cell.budget_role_grants
    DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
    EXECUTE FUNCTION oly_cell.guard_budget_role_grant_cascade();

-- TRUNCATE guards ---------------------------------------------------------

-- TRUNCATE bypasses row triggers, so every budget table gets a statement-level guard:
-- authority rows are never wiped wholesale (recovery/logical restore rely on them).
CREATE FUNCTION oly_cell.guard_budget_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'budget.truncate_denied';
END $$;
CREATE TRIGGER budget_periods_no_truncate BEFORE TRUNCATE
    ON oly_cell.budget_periods
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_budget_truncate();
CREATE TRIGGER budget_nodes_no_truncate BEFORE TRUNCATE
    ON oly_cell.budget_nodes
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_budget_truncate();
CREATE TRIGGER budget_entries_no_truncate BEFORE TRUNCATE
    ON oly_cell.budget_entries
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_budget_truncate();
CREATE TRIGGER budget_reservations_no_truncate BEFORE TRUNCATE
    ON oly_cell.budget_reservations
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_budget_truncate();
CREATE TRIGGER budget_commands_no_truncate BEFORE TRUNCATE
    ON oly_cell.budget_commands
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_budget_truncate();
CREATE TRIGGER budget_owners_no_truncate BEFORE TRUNCATE
    ON oly_cell.budget_owners
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_budget_truncate();
CREATE TRIGGER budget_roles_no_truncate BEFORE TRUNCATE
    ON oly_cell.budget_roles
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_budget_truncate();
CREATE TRIGGER budget_role_grants_no_truncate BEFORE TRUNCATE
    ON oly_cell.budget_role_grants
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_budget_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (20, '0020_budget');
COMMIT;
