-- Permanent prevention of the exact immutable install candidate; no successor or resolution.
-- Deployment prerequisite: stop admission and drain old writers, snapshots and prepared
-- transactions before applying this migration. DDL locks alone do not drain old snapshots.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 7
                   AND candidate = '0007_task_install_candidates') THEN
        RAISE EXCEPTION 'task candidate prevention requires migration 0007';
    END IF;
END $$;

ALTER TABLE oly_cell.task_install_candidates
    ADD COLUMN prevented_at_ms bigint,
    ADD COLUMN prevention_epoch bigint,
    ADD CONSTRAINT task_install_candidate_prevention_pair CHECK (
        (prevented_at_ms IS NULL AND prevention_epoch IS NULL) OR
        (prevented_at_ms IS NOT NULL AND prevention_epoch IS NOT NULL AND prevention_epoch > 0
         AND installed_at_ms IS NULL AND confirmed_at_ms IS NULL));
CREATE INDEX task_install_candidates_installable ON oly_cell.task_install_candidates
    (partition_id, tenant_id, stream_id, task_id, generation, attempt)
    WHERE confirmed_at_ms IS NULL AND prevented_at_ms IS NULL;

-- Keep every schema-7 immutable field, INSERT rule, installed->confirmed rule and proof.
CREATE OR REPLACE FUNCTION oly_cell.guard_task_install_candidate() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    owner_row oly_cell.partitions%ROWTYPE;
    head_row oly_cell.stream_heads%ROWTYPE;
    task_row oly_cell.tasks%ROWTYPE;
    journal_row oly_cell.task_result_journal%ROWTYPE;
    receipt_row oly_cell.receipts%ROWTYPE;
    permissions bigint;
BEGIN
    IF TG_OP = 'DELETE' THEN RAISE EXCEPTION 'cell.install_candidate_immutable'; END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.prevented_at_ms IS NOT NULL OR NEW.prevention_epoch IS NOT NULL OR
           NEW.installed_at_ms IS NOT NULL OR NEW.confirmed_at_ms IS NOT NULL OR
           NOT EXISTS (
               SELECT 1 FROM oly_cell.task_result_journal original_journal
               JOIN oly_cell.tasks original_task ON original_task.tenant_id = original_journal.tenant_id
                 AND original_task.task_id = original_journal.task_id
               WHERE original_journal.tenant_id = NEW.tenant_id AND original_journal.task_id = NEW.task_id
                 AND original_journal.stream_id = NEW.stream_id AND original_journal.partition_id = NEW.partition_id
                 AND original_journal.generation = NEW.generation AND original_journal.attempt = NEW.attempt
                 AND original_journal.payload_digest = NEW.original_payload_digest AND original_journal.installed_at_ms IS NULL
                 AND original_task.generation = NEW.generation AND original_task.attempt = NEW.attempt
                 AND original_task.state IN ('claimed', 'dispatching', 'unknown', 'result')) THEN
            RAISE EXCEPTION 'cell.install_candidate_immutable';
        END IF;
        RETURN NEW;
    END IF;
    IF (NEW.tenant_id, NEW.task_id, NEW.stream_id, NEW.partition_id, NEW.generation, NEW.attempt,
        NEW.original_payload_digest, NEW.candidate_id, NEW.batch_digest, NEW.batch_bytes,
        NEW.created_epoch, NEW.created_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.task_id, OLD.stream_id, OLD.partition_id, OLD.generation, OLD.attempt,
        OLD.original_payload_digest, OLD.candidate_id, OLD.batch_digest, OLD.batch_bytes,
        OLD.created_epoch, OLD.created_at_ms) THEN
        RAISE EXCEPTION 'cell.install_candidate_immutable';
    END IF;
    IF OLD.prevented_at_ms IS NOT NULL THEN
        RAISE EXCEPTION 'cell.candidate_never_install';
    END IF;
    IF NEW.prevented_at_ms IS NOT NULL OR NEW.prevention_epoch IS NOT NULL THEN
        IF OLD.installed_at_ms IS NOT NULL OR OLD.confirmed_at_ms IS NOT NULL THEN
            RAISE EXCEPTION 'cell.candidate_already_installed';
        END IF;
        IF NEW.prevented_at_ms IS NULL OR NEW.prevention_epoch IS NULL OR
           (NEW.installed_at_ms, NEW.installed_principal_id, NEW.installed_action,
            NEW.installed_command_id, NEW.installed_request_digest, NEW.confirmed_at_ms)
           IS DISTINCT FROM
           (OLD.installed_at_ms, OLD.installed_principal_id, OLD.installed_action,
            OLD.installed_command_id, OLD.installed_request_digest, OLD.confirmed_at_ms) THEN
            RAISE EXCEPTION 'cell.install_candidate_immutable';
        END IF;
        -- UPDATE already owns the candidate tuple. NOWAIT on earlier locks avoids
        -- waiting in reverse order against an installer holding stream -> candidate.
        SELECT * INTO owner_row FROM oly_cell.partitions
          WHERE partition_id=NEW.partition_id FOR SHARE NOWAIT;
        IF NOT FOUND OR owner_row.phase <> 'active' OR owner_row.owner_epoch <> NEW.prevention_epoch
           OR NEW.prevention_epoch <= 0 THEN RAISE EXCEPTION 'cell.stale_owner'; END IF;
        SELECT * INTO head_row FROM oly_cell.stream_heads
          WHERE tenant_id=NEW.tenant_id AND stream_id=NEW.stream_id FOR UPDATE NOWAIT;
        IF NOT FOUND OR head_row.partition_id <> NEW.partition_id THEN
            RAISE EXCEPTION 'cell.task_scope_mismatch';
        END IF;
        IF head_row.lifecycle <> 'active' THEN RAISE EXCEPTION 'cell.lifecycle_denied'; END IF;
        -- Publish a stream tuple version as well as the candidate version. An RR
        -- dependency writer whose snapshot predates candidate INSERT must fail its
        -- stream lock rather than miss the candidate entirely. Revisions stay intact.
        UPDATE oly_cell.stream_heads SET state_revision=state_revision
          WHERE tenant_id=NEW.tenant_id AND stream_id=NEW.stream_id;
        SELECT * INTO task_row FROM oly_cell.tasks
          WHERE tenant_id=NEW.tenant_id AND task_id=NEW.task_id FOR UPDATE NOWAIT;
        IF NOT FOUND OR task_row.stream_id <> NEW.stream_id OR task_row.partition_id <> NEW.partition_id
           OR task_row.generation <> NEW.generation OR task_row.attempt <> NEW.attempt
           OR task_row.state NOT IN ('claimed','dispatching','unknown','result') THEN
            RAISE EXCEPTION 'cell.task_not_installable';
        END IF;
        SELECT * INTO journal_row FROM oly_cell.task_result_journal
          WHERE tenant_id=NEW.tenant_id AND task_id=NEW.task_id
            AND generation=NEW.generation AND attempt=NEW.attempt FOR UPDATE NOWAIT;
        IF NOT FOUND OR journal_row.stream_id <> NEW.stream_id OR journal_row.partition_id <> NEW.partition_id
           OR journal_row.payload_digest <> NEW.original_payload_digest OR journal_row.installed_at_ms IS NOT NULL THEN
            RAISE EXCEPTION 'cell.result_installation_unproven';
        END IF;
        -- Receipt is read under the shared stream barrier, never locked after candidate.
        SELECT * INTO receipt_row FROM oly_cell.receipts WHERE tenant_id=task_row.tenant_id
          AND stream_id=task_row.stream_id AND principal_id=task_row.origin_principal_id
          AND action=task_row.origin_action AND command_id=task_row.origin_command_id;
        IF NOT FOUND OR receipt_row.partition_id <> NEW.partition_id OR receipt_row.terminal_at_ms IS NOT NULL
           OR receipt_row.state IN ('committed','denied','cancelled','failed') THEN
            RAISE EXCEPTION 'cell.result_installation_unproven';
        END IF;
        SELECT a.permissions INTO permissions FROM oly_cell.acl a
          WHERE a.tenant_id=task_row.tenant_id AND a.stream_id=task_row.stream_id
            AND a.principal_id=task_row.origin_principal_id;
        IF NOT FOUND OR receipt_row.required_permissions IS NULL OR receipt_row.required_permissions <= 0
           OR permissions < 0 OR (permissions & receipt_row.required_permissions) <> receipt_row.required_permissions THEN
            RAISE EXCEPTION 'cell.permission_denied';
        END IF;
        NEW.prevented_at_ms := oly_cell.wall_ms();
        RETURN NEW;
    END IF;
    IF OLD.installed_at_ms IS NULL THEN
        IF NEW.installed_at_ms IS NULL OR NEW.confirmed_at_ms IS NOT NULL THEN
            RAISE EXCEPTION 'cell.install_candidate_immutable';
        END IF;
    ELSIF OLD.confirmed_at_ms IS NULL THEN
        IF NEW.installed_at_ms IS DISTINCT FROM OLD.installed_at_ms OR
           (NEW.installed_principal_id, NEW.installed_action, NEW.installed_command_id,
            NEW.installed_request_digest) IS DISTINCT FROM
           (OLD.installed_principal_id, OLD.installed_action, OLD.installed_command_id,
            OLD.installed_request_digest) OR NEW.confirmed_at_ms IS NULL THEN
            RAISE EXCEPTION 'cell.install_candidate_immutable';
        END IF;
    ELSE
        RAISE EXCEPTION 'cell.install_candidate_immutable';
    END IF;
    IF NEW.confirmed_at_ms IS NOT NULL AND NOT EXISTS (
        SELECT 1 FROM oly_cell.task_result_journal j
        WHERE j.tenant_id = NEW.tenant_id AND j.task_id = NEW.task_id
          AND j.stream_id = NEW.stream_id AND j.partition_id = NEW.partition_id
          AND j.generation = NEW.generation AND j.attempt = NEW.attempt
          AND j.payload_digest = NEW.original_payload_digest AND j.installed_at_ms IS NOT NULL
          AND j.installed_principal_id = NEW.installed_principal_id
          AND j.installed_action = NEW.installed_action
          AND j.installed_command_id = NEW.installed_command_id
          AND j.installed_request_digest = NEW.installed_request_digest) THEN
        RAISE EXCEPTION 'cell.result_installation_unproven';
    END IF;
    RETURN NEW;
END $$;

-- Serialize dependency changes with the candidate tuple even if an RR snapshot
-- still sees it pending. Do not predicate the lock on prevented_at_ms: that would
-- skip the very version change this barrier must detect. NOWAIT avoids reverse waits.
CREATE FUNCTION oly_cell.guard_prevented_candidate_dependency() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE locked_candidate oly_cell.task_install_candidates%ROWTYPE;
BEGIN
    IF TG_OP = 'UPDATE' THEN
        IF TG_TABLE_NAME = 'receipts' THEN
            IF NEW.state NOT IN ('committed','denied','cancelled','failed')
               AND NEW.terminal_at_ms IS NULL THEN RETURN NEW; END IF;
        ELSIF TG_TABLE_NAME = 'tasks' THEN
            IF NEW.generation=OLD.generation AND NEW.attempt=OLD.attempt
               AND NEW.state IN ('claimed','dispatching','unknown','result') THEN RETURN NEW; END IF;
        ELSE
            IF NEW.installed_at_ms IS NULL THEN RETURN NEW; END IF;
        END IF;
    END IF;
    -- Always acquire this full-scope barrier before candidate discovery, including
    -- absence in an old snapshot. A prevention writes a new stream tuple version.
    PERFORM 1 FROM oly_cell.stream_heads
      WHERE tenant_id=OLD.tenant_id AND stream_id=OLD.stream_id FOR UPDATE NOWAIT;
    IF NOT FOUND THEN RAISE EXCEPTION 'cell.stream_missing'; END IF;
    IF TG_TABLE_NAME = 'receipts' THEN
        FOR locked_candidate IN SELECT c.* FROM oly_cell.task_install_candidates c
          JOIN oly_cell.tasks t ON t.tenant_id=c.tenant_id AND t.task_id=c.task_id
          WHERE t.tenant_id=OLD.tenant_id AND t.stream_id=OLD.stream_id
            AND t.origin_principal_id=OLD.principal_id AND t.origin_action=OLD.action
            AND t.origin_command_id=OLD.command_id
          ORDER BY c.task_id,c.generation,c.attempt FOR UPDATE OF c NOWAIT
        LOOP
            IF locked_candidate.prevented_at_ms IS NOT NULL THEN
                RAISE EXCEPTION 'cell.candidate_never_install';
            END IF;
        END LOOP;
    ELSE
        FOR locked_candidate IN SELECT c.* FROM oly_cell.task_install_candidates c
          WHERE c.tenant_id=OLD.tenant_id AND c.task_id=OLD.task_id
            AND c.generation=OLD.generation AND c.attempt=OLD.attempt
          FOR UPDATE NOWAIT
        LOOP
            IF locked_candidate.prevented_at_ms IS NOT NULL THEN
                RAISE EXCEPTION 'cell.candidate_never_install';
            END IF;
        END LOOP;
    END IF;
    IF TG_OP = 'DELETE' THEN RETURN OLD; END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER task_candidate_prevention_dependency BEFORE UPDATE OR DELETE ON oly_cell.tasks
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_prevented_candidate_dependency();
CREATE TRIGGER journal_candidate_prevention_dependency BEFORE UPDATE OR DELETE ON oly_cell.task_result_journal
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_prevented_candidate_dependency();
CREATE TRIGGER receipt_candidate_prevention_dependency BEFORE UPDATE OR DELETE ON oly_cell.receipts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_prevented_candidate_dependency();

-- Existing schema-7 candidate proof and journal link triggers remain installed.
-- This proof also runs for changes to dependencies, including later statements in
-- the prevention transaction. It is restricted to permanently prevented candidates.
CREATE FUNCTION oly_cell.prove_candidate_prevention() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE candidate_row oly_cell.task_install_candidates%ROWTYPE;
BEGIN
    IF TG_TABLE_NAME = 'receipts' THEN
        FOR candidate_row IN SELECT x.* FROM oly_cell.task_install_candidates x
          JOIN oly_cell.tasks t ON t.tenant_id=x.tenant_id AND t.task_id=x.task_id
          WHERE t.tenant_id=NEW.tenant_id AND t.stream_id=NEW.stream_id
            AND t.origin_principal_id=NEW.principal_id AND t.origin_action=NEW.action
            AND t.origin_command_id=NEW.command_id AND x.prevented_at_ms IS NOT NULL
        LOOP
            IF NOT EXISTS (SELECT 1 FROM oly_cell.task_result_journal j
              JOIN oly_cell.tasks t ON t.tenant_id=j.tenant_id AND t.task_id=j.task_id
              JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id
                AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action
                AND r.command_id=t.origin_command_id
              WHERE j.tenant_id=candidate_row.tenant_id AND j.task_id=candidate_row.task_id
                AND j.stream_id=candidate_row.stream_id AND j.partition_id=candidate_row.partition_id
                AND j.generation=candidate_row.generation AND j.attempt=candidate_row.attempt
                AND j.payload_digest=candidate_row.original_payload_digest AND j.installed_at_ms IS NULL
                AND t.stream_id=candidate_row.stream_id AND t.partition_id=candidate_row.partition_id
                AND t.generation=candidate_row.generation AND t.attempt=candidate_row.attempt
                AND t.state IN ('claimed','dispatching','unknown','result')
                AND r.partition_id=candidate_row.partition_id AND r.terminal_at_ms IS NULL
                AND r.state NOT IN ('committed','denied','cancelled','failed')) THEN
                RAISE EXCEPTION 'cell.candidate_never_install';
            END IF;
        END LOOP;
    ELSE
        IF EXISTS (SELECT 1 FROM oly_cell.task_install_candidates c
          WHERE c.tenant_id=NEW.tenant_id AND c.task_id=NEW.task_id
            AND c.prevented_at_ms IS NOT NULL AND NOT EXISTS (
              SELECT 1 FROM oly_cell.task_result_journal j
              JOIN oly_cell.tasks t ON t.tenant_id=j.tenant_id AND t.task_id=j.task_id
              JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id
                AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action
                AND r.command_id=t.origin_command_id
              WHERE j.tenant_id=c.tenant_id AND j.task_id=c.task_id
                AND j.stream_id=c.stream_id AND j.partition_id=c.partition_id
                AND j.generation=c.generation AND j.attempt=c.attempt
                AND j.payload_digest=c.original_payload_digest AND j.installed_at_ms IS NULL
                AND t.stream_id=c.stream_id AND t.partition_id=c.partition_id
                AND t.generation=c.generation AND t.attempt=c.attempt
                AND t.state IN ('claimed','dispatching','unknown','result')
                AND r.partition_id=c.partition_id AND r.terminal_at_ms IS NULL
                AND r.state NOT IN ('committed','denied','cancelled','failed'))) THEN
            RAISE EXCEPTION 'cell.candidate_never_install';
        END IF;
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER task_candidate_prevention_proof AFTER INSERT OR UPDATE
    ON oly_cell.task_install_candidates DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.prove_candidate_prevention();
CREATE CONSTRAINT TRIGGER task_candidate_prevention_task_proof AFTER UPDATE
    ON oly_cell.tasks DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.prove_candidate_prevention();
CREATE CONSTRAINT TRIGGER task_candidate_prevention_journal_proof AFTER UPDATE
    ON oly_cell.task_result_journal DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.prove_candidate_prevention();
CREATE CONSTRAINT TRIGGER task_candidate_prevention_receipt_proof AFTER UPDATE
    ON oly_cell.receipts DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.prove_candidate_prevention();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (8, '0008_task_candidate_prevention');
COMMIT;
