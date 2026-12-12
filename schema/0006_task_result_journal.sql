-- Known external results remain immutable evidence, never executable guard snapshots.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 3
                   AND candidate = '0003_dispatch_authorization') THEN
        RAISE EXCEPTION 'task result journal requires migration 0003';
    END IF;
END $$;

CREATE TABLE oly_cell.task_result_journal (
    tenant_id oly_cell.id16 NOT NULL,
    task_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    generation bigint NOT NULL CHECK (generation > 0),
    attempt bigint NOT NULL CHECK (attempt > 0),
    retained_epoch bigint NOT NULL CHECK (retained_epoch > 0),
    codec_version bigint NOT NULL CHECK (codec_version BETWEEN 1 AND 4294967295),
    payload bytea NOT NULL CHECK (octet_length(payload) BETWEEN 1 AND 16777216),
    payload_digest oly_cell.digest32 NOT NULL,
    retained_at_ms bigint NOT NULL DEFAULT oly_cell.wall_ms(),
    installed_at_ms bigint,
    installed_principal_id oly_cell.id16,
    installed_action text COLLATE "C",
    installed_command_id oly_cell.id16,
    installed_request_digest oly_cell.digest32,
    PRIMARY KEY (tenant_id, task_id, generation, attempt),
    FOREIGN KEY (tenant_id, task_id) REFERENCES oly_cell.tasks(tenant_id, task_id),
    FOREIGN KEY (tenant_id, stream_id, task_id)
        REFERENCES oly_cell.tasks(tenant_id, stream_id, task_id),
    FOREIGN KEY (tenant_id, stream_id, partition_id)
        REFERENCES oly_cell.stream_heads(tenant_id, stream_id, partition_id),
    FOREIGN KEY (tenant_id, installed_principal_id, stream_id, installed_action, installed_command_id)
        REFERENCES oly_cell.receipts(tenant_id, principal_id, stream_id, action, command_id),
    CHECK ((installed_at_ms IS NULL AND installed_principal_id IS NULL AND installed_action IS NULL
            AND installed_command_id IS NULL AND installed_request_digest IS NULL)
        OR (installed_at_ms IS NOT NULL AND installed_principal_id IS NOT NULL AND installed_action IS NOT NULL
            AND installed_command_id IS NOT NULL AND installed_request_digest IS NOT NULL))
);
CREATE INDEX task_result_journal_outstanding ON oly_cell.task_result_journal
    (partition_id, tenant_id, stream_id, task_id, generation, attempt)
    WHERE installed_at_ms IS NULL;

CREATE FUNCTION oly_cell.guard_task_result_journal() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN RAISE EXCEPTION 'cell.result_journal_immutable'; END IF;
    IF TG_OP = 'INSERT' THEN
        IF NEW.installed_at_ms IS NOT NULL THEN RAISE EXCEPTION 'cell.result_journal_immutable'; END IF;
        RETURN NEW;
    END IF;
    IF (NEW.tenant_id, NEW.task_id, NEW.stream_id, NEW.partition_id, NEW.generation, NEW.attempt,
        NEW.retained_epoch, NEW.codec_version, NEW.payload, NEW.payload_digest, NEW.retained_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.task_id, OLD.stream_id, OLD.partition_id, OLD.generation, OLD.attempt,
        OLD.retained_epoch, OLD.codec_version, OLD.payload, OLD.payload_digest, OLD.retained_at_ms)
       OR OLD.installed_at_ms IS NOT NULL OR NEW.installed_at_ms IS NULL THEN
        RAISE EXCEPTION 'cell.result_journal_immutable';
    END IF;
    IF NOT EXISTS (
        SELECT 1 FROM oly_cell.tasks t JOIN oly_cell.receipts r
          ON r.tenant_id = NEW.tenant_id AND r.stream_id = NEW.stream_id
         AND r.principal_id = NEW.installed_principal_id AND r.action = NEW.installed_action
         AND r.command_id = NEW.installed_command_id AND r.request_digest = NEW.installed_request_digest
        WHERE t.tenant_id = NEW.tenant_id AND t.task_id = NEW.task_id
          AND t.stream_id = NEW.stream_id AND t.generation = NEW.generation AND t.attempt = NEW.attempt
          AND t.state = 'terminal' AND r.state IN ('committed', 'denied', 'cancelled', 'failed')
          AND t.result = r.result) THEN
        RAISE EXCEPTION 'cell.result_installation_unproven';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER task_result_journal_immutable BEFORE INSERT OR UPDATE OR DELETE
    ON oly_cell.task_result_journal FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_task_result_journal();

-- Task row locks serialize retain/install/recover/dispatch. Known results cannot
-- authorize a new outbound handoff or replace their evidence with retry/unknown.
CREATE FUNCTION oly_cell.guard_retained_task_result() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF (NEW.generation <> OLD.generation OR NEW.attempt <> OLD.attempt
        OR (NEW.state <> OLD.state AND NEW.state IN ('ready', 'unknown', 'dispatching')))
       AND EXISTS (SELECT 1 FROM oly_cell.task_result_journal j
          WHERE j.tenant_id = OLD.tenant_id AND j.task_id = OLD.task_id
            AND j.stream_id = OLD.stream_id AND j.generation = OLD.generation
            AND j.attempt = OLD.attempt AND j.installed_at_ms IS NULL) THEN
        RAISE EXCEPTION 'cell.result_retained';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER task_retained_result BEFORE UPDATE ON oly_cell.tasks
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_retained_task_result();

-- Intent insertion and sent updates (even sent -> sent replays) are dispatch grants.
-- Resolution to result/terminal stays permitted, preserving atomic business install.
CREATE FUNCTION oly_cell.guard_retained_attempt_dispatch() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF NEW.state = 'dispatching' AND NEW.external_request_state IN ('intent', 'sent') THEN
        PERFORM 1 FROM oly_cell.tasks t
          WHERE t.tenant_id = NEW.tenant_id AND t.task_id = NEW.task_id FOR UPDATE;
        IF EXISTS (SELECT 1 FROM oly_cell.task_result_journal j
          WHERE j.tenant_id = NEW.tenant_id AND j.task_id = NEW.task_id
            AND j.generation = NEW.generation AND j.attempt = NEW.attempt
            AND j.installed_at_ms IS NULL) THEN
            RAISE EXCEPTION 'cell.result_retained';
        END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER attempt_retained_result BEFORE INSERT OR UPDATE ON oly_cell.task_attempts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_retained_attempt_dispatch();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (6, '0006_task_result_journal');
COMMIT;
