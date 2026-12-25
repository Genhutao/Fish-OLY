-- Candidate migration 0037_director_autonomy_default_pause, PostgreSQL 17+.
-- New director state rows are paused until an authorized resume explicitly enables
-- autonomous execution. Existing persisted rows are left untouched.
BEGIN;

ALTER TABLE oly_cell.director_states
    ALTER COLUMN mode SET DEFAULT 'paused_autonomy';

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (37, '0037_director_autonomy_default_pause');
COMMIT;
