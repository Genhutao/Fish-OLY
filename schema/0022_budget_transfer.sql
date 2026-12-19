-- Candidate migration 0022_budget_transfer, PostgreSQL 17+.
--
-- F4 boundary increment: explicit escrow relocation between two disjoint non-root
-- subtrees of one tenant budget period. A transfer only moves still-unused capacity
-- (source limit and the source parent's allocated_out fall, target limit and the target
-- parent's allocated_out rise by the same amount) and never moves consumed or reserved
-- amounts. Two new immutable journal entry kinds record the paired movement:
--   transfer_out -- source node loses limit, or the source parent loses allocated_out
--   transfer_in  -- target node gains limit, or the target parent gains allocated_out
-- The store still updates the node heads before appending entries, so the 0020 snapshot
-- trigger validates every transfer entry exactly like allocation entries. Additive only:
-- existing migrations, tables, rows and grants are untouched; 0001-0021 are not modified.
-- Also adds a (tenant, unit, period_no, reservation_id) index for bounded reservation
-- audit reads that filter by state/node or walk the reservation_id keyset.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=21
                   AND candidate='0021_timeline') THEN
        RAISE EXCEPTION 'budget transfer requires migration 0021';
    END IF;
END $$;

-- Widen the entry-kind vocabulary with the two escrow relocation kinds. The constraint
-- is dropped and recreated with its canonical name; every previously accepted kind stays
-- accepted, so existing journal rows keep validating.
ALTER TABLE oly_cell.budget_entries
    DROP CONSTRAINT budget_entries_kind_check;
ALTER TABLE oly_cell.budget_entries
    ADD CONSTRAINT budget_entries_kind_check
    CHECK (kind IN ('grant', 'allocate', 'reclaim', 'reserve', 'release', 'settle',
                    'carry_out', 'carry_in', 'downgrade', 'forfeit',
                    'transfer_out', 'transfer_in'));
COMMENT ON COLUMN oly_cell.budget_entries.kind IS
    'journal entry kind: grant/allocate/reclaim/reserve/release/settle/carry_out/'
    'carry_in/downgrade/forfeit plus transfer_out/transfer_in escrow relocation.';

-- Reservation audit keyset: (tenant, unit, period_no, reservation_id) ordered scans with
-- optional state/node predicates appended from the existing state index.
CREATE INDEX budget_reservations_audit
    ON oly_cell.budget_reservations(tenant_id, unit, period_no, reservation_id);

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (22, '0022_budget_transfer');
COMMIT;
