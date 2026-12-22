-- Candidate migration 0030_budget_reservation_expiry, PostgreSQL 17+.
--
-- F4+ reservation expiry convergence: an explicit lease policy on budget_reservations
-- plus a terminal 'expired' reservation state and immutable 'expire' journal kind.
-- Manual reservations keep their pre-existing semantics: expires_at_ms is informational
-- only and expiry never auto-releases. A lease reservation requires expires_at_ms and
-- may be finalized exactly once by an explicit expiry command once database time reaches
-- the deadline; expiry releases the remaining reserved amount (reserved -> 0) and never
-- touches consumed, limit, allocated_out or settled_amount. Additive only: existing
-- migrations/tables/rows keep their meaning (old rows default to manual). Also adds a
-- partial due-lease index for bounded background convergence scans.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=29
                   AND candidate='0029_director_batches') THEN
        RAISE EXCEPTION 'budget reservation expiry requires migration 0029';
    END IF;
END $$;

ALTER TABLE oly_cell.budget_reservations
    ADD COLUMN expiry_policy text COLLATE "C" NOT NULL DEFAULT 'manual';
ALTER TABLE oly_cell.budget_reservations
    ADD CONSTRAINT budget_reservations_expiry_policy_check
    CHECK (expiry_policy IN ('manual', 'lease')
           AND (expiry_policy <> 'lease' OR expires_at_ms IS NOT NULL));
COMMENT ON COLUMN oly_cell.budget_reservations.expiry_policy IS
    'manual: expires_at_ms is informational and never auto-released; lease: explicit '
    'TTL lease that a bounded expiry command may release once at/after expires_at_ms.';

-- Widen the reservation state vocabulary with the terminal expired state. Final rows
-- remain frozen (settled_amount stays NULL for released/expired).
ALTER TABLE oly_cell.budget_reservations
    DROP CONSTRAINT budget_reservations_state_check;
ALTER TABLE oly_cell.budget_reservations
    ADD CONSTRAINT budget_reservations_state_check
    CHECK (state IN ('reserved', 'settled', 'released', 'expired'));

-- Replace the reservation guard so expiry_policy is immutable and the one-shot terminal
-- transition accepts reserved -> expired in addition to settled/released.
CREATE OR REPLACE FUNCTION oly_cell.guard_budget_reservation() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'budget.reservation_immutable';
    END IF;
    IF (NEW.reservation_id, NEW.tenant_id, NEW.unit, NEW.period_no, NEW.node_id,
        NEW.amount, NEW.command_id, NEW.request_digest, NEW.actor_id,
        NEW.created_at_ms, NEW.expires_at_ms, NEW.expiry_policy)
       IS DISTINCT FROM
       (OLD.reservation_id, OLD.tenant_id, OLD.unit, OLD.period_no, OLD.node_id,
        OLD.amount, OLD.command_id, OLD.request_digest, OLD.actor_id,
        OLD.created_at_ms, OLD.expires_at_ms, OLD.expiry_policy) THEN
        RAISE EXCEPTION 'budget.reservation_immutable';
    END IF;
    IF OLD.state <> 'reserved' THEN
        RAISE EXCEPTION 'budget.reservation_final';
    END IF;
    IF NEW.state NOT IN ('settled', 'released', 'expired') THEN
        RAISE EXCEPTION 'budget.reservation_transition_denied';
    END IF;
    RETURN NEW;
END $$;

-- Widen the immutable journal kind vocabulary with expire (deltas are snapshot-checked by
-- the 0020 insert trigger exactly like release).
ALTER TABLE oly_cell.budget_entries
    DROP CONSTRAINT budget_entries_kind_check;
ALTER TABLE oly_cell.budget_entries
    ADD CONSTRAINT budget_entries_kind_check
    CHECK (kind IN ('grant', 'allocate', 'reclaim', 'reserve', 'release', 'settle',
                    'carry_out', 'carry_in', 'downgrade', 'forfeit',
                    'transfer_out', 'transfer_in', 'expire'));
COMMENT ON COLUMN oly_cell.budget_entries.kind IS
    'journal entry kind: grant/allocate/reclaim/reserve/release/settle/carry_out/'
    'carry_in/downgrade/forfeit/transfer_out/transfer_in plus expire TTL release.';

-- Bounded due-lease scan: reserved lease rows ordered by deadline then reservation id.
CREATE INDEX budget_reservations_lease_due
    ON oly_cell.budget_reservations(tenant_id, unit, expires_at_ms, reservation_id)
    WHERE state = 'reserved' AND expiry_policy = 'lease';

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (30, '0030_budget_reservation_expiry');
COMMIT;
