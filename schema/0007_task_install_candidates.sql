-- Immutable, durable fresh install candidates for known task results.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 6
                   AND candidate = '0006_task_result_journal') THEN
        RAISE EXCEPTION 'task install candidates require migration 0006';
    END IF;
END $$;

CREATE TABLE oly_cell.task_install_candidates (
    tenant_id oly_cell.id16 NOT NULL,
    task_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    generation bigint NOT NULL CHECK (generation > 0),
    attempt bigint NOT NULL CHECK (attempt > 0),
    original_payload_digest oly_cell.digest32 NOT NULL,
    candidate_id oly_cell.id16 NOT NULL,
    batch_digest oly_cell.digest32 NOT NULL,
    batch_bytes bytea NOT NULL CHECK (octet_length(batch_bytes) BETWEEN 1 AND 16777216),
    created_epoch bigint NOT NULL CHECK (created_epoch > 0),
    created_at_ms bigint NOT NULL DEFAULT oly_cell.wall_ms(),
    installed_at_ms bigint,
    installed_principal_id oly_cell.id16,
    installed_action text COLLATE "C",
    installed_command_id oly_cell.id16,
    installed_request_digest oly_cell.digest32,
    confirmed_at_ms bigint,
    PRIMARY KEY (tenant_id, task_id, generation, attempt),
    FOREIGN KEY (tenant_id, task_id, generation, attempt)
        REFERENCES oly_cell.task_result_journal(tenant_id, task_id, generation, attempt),
    FOREIGN KEY (tenant_id, stream_id, task_id)
        REFERENCES oly_cell.tasks(tenant_id, stream_id, task_id),
    FOREIGN KEY (tenant_id, stream_id, partition_id)
        REFERENCES oly_cell.stream_heads(tenant_id, stream_id, partition_id),
    FOREIGN KEY (tenant_id, installed_principal_id, stream_id, installed_action, installed_command_id)
        REFERENCES oly_cell.receipts(tenant_id, principal_id, stream_id, action, command_id),
    CHECK ((installed_at_ms IS NULL AND installed_principal_id IS NULL AND installed_action IS NULL
            AND installed_command_id IS NULL AND installed_request_digest IS NULL AND confirmed_at_ms IS NULL)
        OR (installed_at_ms IS NOT NULL AND installed_principal_id IS NOT NULL AND installed_action IS NOT NULL
            AND installed_command_id IS NOT NULL AND installed_request_digest IS NOT NULL)),
    CHECK (confirmed_at_ms IS NULL OR installed_at_ms IS NOT NULL)
);
CREATE INDEX task_install_candidates_unconfirmed ON oly_cell.task_install_candidates
    (partition_id, tenant_id, stream_id, task_id, generation, attempt)
    WHERE confirmed_at_ms IS NULL;

CREATE FUNCTION oly_cell.guard_task_install_candidate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN RAISE EXCEPTION 'cell.install_candidate_immutable'; END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.installed_at_ms IS NOT NULL OR NEW.confirmed_at_ms IS NOT NULL OR
           NOT EXISTS (
               SELECT 1 FROM oly_cell.task_result_journal j
               JOIN oly_cell.tasks t ON t.tenant_id = j.tenant_id AND t.task_id = j.task_id
               WHERE j.tenant_id = NEW.tenant_id AND j.task_id = NEW.task_id
                 AND j.stream_id = NEW.stream_id AND j.partition_id = NEW.partition_id
                 AND j.generation = NEW.generation AND j.attempt = NEW.attempt
                 AND j.payload_digest = NEW.original_payload_digest AND j.installed_at_ms IS NULL
                 AND t.generation = NEW.generation AND t.attempt = NEW.attempt
                 AND t.state IN ('claimed', 'dispatching', 'unknown', 'result')) THEN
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
CREATE TRIGGER task_install_candidate_immutable BEFORE INSERT OR UPDATE OR DELETE
    ON oly_cell.task_install_candidates FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_task_install_candidate();

-- Once a result key is candidate-managed, the schema-6 journal may only be marked installed
-- by the exact candidate link written in the same business transaction. This also fences
-- direct adapter bypasses of the candidate-aware install method.
CREATE FUNCTION oly_cell.guard_candidate_result_install() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF NEW.installed_at_ms IS NOT NULL AND EXISTS (
        SELECT 1 FROM oly_cell.task_install_candidates c
        WHERE c.tenant_id = NEW.tenant_id AND c.task_id = NEW.task_id
          AND c.generation = NEW.generation AND c.attempt = NEW.attempt
          AND c.original_payload_digest = NEW.payload_digest
          AND (c.installed_at_ms IS NULL OR c.installed_principal_id IS DISTINCT FROM NEW.installed_principal_id
            OR c.installed_action IS DISTINCT FROM NEW.installed_action
            OR c.installed_command_id IS DISTINCT FROM NEW.installed_command_id
            OR c.installed_request_digest IS DISTINCT FROM NEW.installed_request_digest)) THEN
        RAISE EXCEPTION 'cell.candidate_required';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER task_install_candidate_result_link BEFORE UPDATE ON oly_cell.task_result_journal
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_candidate_result_install();

-- Final-state proof avoids circular BEFORE checks: business receipt/task are terminal,
-- then candidate link and journal link are written, and all must agree at COMMIT.
CREATE FUNCTION oly_cell.prove_task_install_candidate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF EXISTS (SELECT 1 FROM oly_cell.task_install_candidates c
        WHERE c.tenant_id=NEW.tenant_id AND c.task_id=NEW.task_id
          AND c.generation=NEW.generation AND c.attempt=NEW.attempt
          AND c.installed_at_ms IS NOT NULL AND NOT EXISTS (
            SELECT 1 FROM oly_cell.task_result_journal j
            JOIN oly_cell.tasks t ON t.tenant_id=j.tenant_id AND t.task_id=j.task_id
            JOIN oly_cell.receipts r ON r.tenant_id=c.tenant_id AND r.stream_id=c.stream_id
              AND r.principal_id=c.installed_principal_id AND r.action=c.installed_action
              AND r.command_id=c.installed_command_id AND r.request_digest=c.installed_request_digest
            WHERE j.tenant_id=c.tenant_id AND j.task_id=c.task_id
              AND j.stream_id=c.stream_id AND j.partition_id=c.partition_id
              AND j.generation=c.generation AND j.attempt=c.attempt
              AND j.payload_digest=c.original_payload_digest AND j.installed_at_ms IS NOT NULL
              AND j.installed_principal_id=c.installed_principal_id AND j.installed_action=c.installed_action
              AND j.installed_command_id=c.installed_command_id
              AND j.installed_request_digest=c.installed_request_digest
              AND t.stream_id=c.stream_id AND t.partition_id=c.partition_id
              AND t.generation=c.generation AND t.attempt=c.attempt AND t.state='terminal'
              AND r.state IN ('committed','denied','cancelled','failed') AND t.result=r.result)) THEN
        RAISE EXCEPTION 'cell.result_installation_unproven';
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER task_install_candidate_proof AFTER INSERT OR UPDATE
    ON oly_cell.task_install_candidates DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.prove_task_install_candidate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (7, '0007_task_install_candidates');
COMMIT;
