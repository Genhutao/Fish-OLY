-- Candidate migration 0002_task_runner_dispatch_guard, PostgreSQL 17+.
--
-- Why this migration exists: 0001 can distinguish "claimed" from "possibly dispatched"
-- only by the presence of a task_attempts row. A bounded task runner must persist the
-- outbound boundary BEFORE calling an executor, yet still be able to retry a task when
-- it has positive proof that no outbound request was made. Deleting the attempt row would
-- destroy the audit evidence and is forbidden.
--
-- This migration therefore adds the persisted attempt phase:
--   intent  = dispatch intent recorded, no outbound request handed off
--   sent    = runner confirmed hand-off; recovery must treat the effect as uncertain
--   unknown = reconciliation required
-- The task trigger additionally permits dispatching -> ready only when the current
-- attempt is still intent-only and the generation advances. The attempt row remains.
BEGIN;

-- Historical 0001 rows were written by manual/older dispatch paths and may already have
-- crossed the outbound boundary. Backfill them as 'sent' (conservative unknown on recovery),
-- never 'intent'. New begin_dispatch inserts explicitly write 'intent'.
ALTER TABLE oly_cell.task_attempts
    ADD COLUMN IF NOT EXISTS external_request_state text COLLATE "C"
        NOT NULL DEFAULT 'sent'
        CHECK (external_request_state IN ('intent', 'sent', 'unknown'));

CREATE OR REPLACE FUNCTION oly_cell.guard_task_transition() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF (NEW.tenant_id, NEW.task_id, NEW.stream_id, NEW.partition_id, NEW.origin_principal_id,
        NEW.origin_action, NEW.origin_command_id, NEW.ticket_id, NEW.input_schema, NEW.input)
        IS DISTINCT FROM (OLD.tenant_id, OLD.task_id, OLD.stream_id, OLD.partition_id, OLD.origin_principal_id,
        OLD.origin_action, OLD.origin_command_id, OLD.ticket_id, OLD.input_schema, OLD.input) THEN
        RAISE EXCEPTION 'immutable task identity/input';
    END IF;
    IF NEW.generation < OLD.generation OR NEW.attempt < OLD.attempt THEN RAISE EXCEPTION 'task generation/attempt regression'; END IF;
    IF NEW.state <> OLD.state AND NOT (
        (OLD.state = 'ready' AND NEW.state IN ('claimed', 'terminal')) OR
        (OLD.state = 'claimed' AND NEW.state IN ('ready', 'dispatching', 'terminal')) OR
        (OLD.state = 'dispatching' AND NEW.state IN ('ready', 'result', 'unknown')) OR
        (OLD.state = 'unknown' AND NEW.state IN ('result', 'terminal')) OR
        (OLD.state = 'result' AND NEW.state = 'terminal')) THEN RAISE EXCEPTION 'unsafe task transition'; END IF;
    IF (OLD.state = 'ready' AND NEW.state = 'claimed') AND
        (NEW.generation <= OLD.generation OR NEW.attempt <> OLD.attempt + 1) THEN
        RAISE EXCEPTION 'claim requires fresh generation and attempt';
    END IF;
    IF OLD.state = 'claimed' AND NEW.state = 'ready' THEN
        IF NEW.generation <= OLD.generation OR EXISTS (SELECT 1 FROM oly_cell.task_attempts a
            WHERE a.tenant_id = OLD.tenant_id AND a.task_id = OLD.task_id AND a.attempt = OLD.attempt) THEN
            RAISE EXCEPTION 'possibly dispatched attempt requires reconciliation';
        END IF;
    END IF;
    IF OLD.state = 'dispatching' AND NEW.state = 'ready' THEN
        IF NEW.generation <= OLD.generation OR NOT EXISTS (
            SELECT 1 FROM oly_cell.task_attempts a
            WHERE a.tenant_id = OLD.tenant_id AND a.task_id = OLD.task_id
              AND a.attempt = OLD.attempt AND a.state = 'dispatching'
              AND a.external_request_state = 'intent') THEN
            RAISE EXCEPTION 'safe retry requires an un-sent dispatch intent';
        END IF;
    END IF;
    IF OLD.state = 'terminal' AND NEW IS DISTINCT FROM OLD THEN RAISE EXCEPTION 'terminal task immutable'; END IF;
    RETURN NEW;
END $$;

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (2, '0002_task_runner_dispatch_guard')
ON CONFLICT (version) DO NOTHING;

COMMIT;
