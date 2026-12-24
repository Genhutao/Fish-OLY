-- Candidate migration 0035_partition_share_lock, PostgreSQL 17+.
-- Narrow least-privilege capability for runtime roles. Every runtime transaction
-- fences itself by taking a shared row lock on the owning partition row
-- (`SELECT ... FOR SHARE`), and PostgreSQL requires UPDATE privilege on at least
-- one column of a table for any row-locking clause. The runtime role intentionally
-- holds only SELECT on oly_cell.partitions and oly_cell.identity_issuers so it can
-- never seal, move, re-epoch partitions or rewrite issuer authority.
--
-- Two fixed-code surfaces receive exactly that shared-lock capability:
--   1. `partition_share_lock(integer)` (SECURITY DEFINER, SQL): the store calls it
--      instead of a direct `FOR SHARE` query and receives the same three columns.
--   2. The existing trigger/check functions that must lock partitions or the
--      issuer row inside the database transaction (`lock_commit_scope`,
--      `check_receipt_issue_window`, `guard_task_install_candidate`,
--      `guard_task_candidate_successor_proposal`,
--      `guard_task_candidate_successor_activation`). Their bodies are fixed and
--      schema-qualified; running them as the schema owner keeps every invariant
--      and NOWAIT lock order while removing the caller's DML privilege requirement.
--      They only read/share-lock authority rows the runtime could already SELECT.
--
-- Additive only: no table, column, constraint, grant or existing body changes,
-- and the lock remains transaction scoped so an admin `FOR UPDATE` owner change
-- still serializes with it.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=34
                   AND candidate='0034_legacy_backlog_drain') THEN
        RAISE EXCEPTION 'partition share lock requires migration 34';
    END IF;
END $$;

CREATE FUNCTION oly_cell.partition_share_lock(p_partition_id integer)
RETURNS TABLE (cell_id oly_cell.id16, owner_epoch bigint, phase text)
LANGUAGE sql
SECURITY DEFINER
SET search_path = pg_catalog
AS $$
    SELECT p.cell_id, p.owner_epoch, p.phase::text
    FROM oly_cell.partitions AS p
    WHERE p.partition_id = p_partition_id
    FOR SHARE
$$;
REVOKE ALL ON FUNCTION oly_cell.partition_share_lock(integer) FROM PUBLIC;

ALTER FUNCTION oly_cell.lock_commit_scope(
    oly_cell.id16, oly_cell.id16, bigint, bigint, bigint, bigint, bigint,
    oly_cell.id16, bigint)
    SECURITY DEFINER
    SET search_path = pg_catalog, oly_cell;
ALTER FUNCTION oly_cell.check_receipt_issue_window()
    SECURITY DEFINER
    SET search_path = pg_catalog, oly_cell;
ALTER FUNCTION oly_cell.guard_task_install_candidate()
    SECURITY DEFINER
    SET search_path = pg_catalog, oly_cell;
ALTER FUNCTION oly_cell.guard_task_candidate_successor_proposal()
    SECURITY DEFINER
    SET search_path = pg_catalog, oly_cell;
ALTER FUNCTION oly_cell.guard_task_candidate_successor_activation()
    SECURITY DEFINER
    SET search_path = pg_catalog, oly_cell;

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (35, '0035_partition_share_lock');
COMMIT;
