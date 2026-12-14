-- Logical input bytes held by pending admissions. Drain writers before applying.
-- Existing pending receipts keep count-only provenance until they terminalize.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=13
                   AND candidate='0013_synchronous_genesis') THEN
        RAISE EXCEPTION 'admission bytes require migration 0013';
    END IF;
END $$;

ALTER TABLE oly_cell.admission_accounts
    ADD COLUMN max_pending_bytes bigint CHECK (max_pending_bytes >= 0),
    ADD COLUMN pending_bytes bigint NOT NULL DEFAULT 0
        CHECK (pending_bytes >= 0 AND pending_bytes <= max_pending_bytes);
ALTER TABLE oly_cell.receipts ADD COLUMN admission_bytes bigint
    CHECK (admission_bytes IS NULL OR (admission_metered AND admission_bytes >= 0));

CREATE OR REPLACE FUNCTION oly_cell.guard_admission_account() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        IF OLD.pending <> 0 OR OLD.pending_bytes <> 0 THEN RAISE EXCEPTION 'cell.admission_account_busy'; END IF;
        RETURN OLD;
    ELSIF TG_OP = 'INSERT' THEN
        IF NEW.pending <> 0 OR NEW.pending_bytes <> 0 THEN RAISE EXCEPTION 'cell.admission_counter_immutable'; END IF;
    ELSE
        IF (NEW.tenant_id, NEW.partition_id, NEW.principal_id) IS DISTINCT FROM
           (OLD.tenant_id, OLD.partition_id, OLD.principal_id) THEN
            RAISE EXCEPTION 'cell.admission_account_immutable';
        END IF;
        IF pg_trigger_depth() = 1 AND (NEW.pending, NEW.pending_bytes) IS DISTINCT FROM
           (OLD.pending, OLD.pending_bytes) THEN RAISE EXCEPTION 'cell.admission_counter_immutable'; END IF;
    END IF;
    RETURN NEW;
END $$;

CREATE OR REPLACE FUNCTION oly_cell.mark_admission() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'UPDATE' THEN
        IF NEW.admission_metered IS DISTINCT FROM OLD.admission_metered OR
           (pg_trigger_depth() = 1 AND NEW.admission_bytes IS DISTINCT FROM OLD.admission_bytes) THEN
            RAISE EXCEPTION 'cell.admission_marker_immutable';
        END IF;
    ELSE
        NEW.admission_metered := NEW.state IN ('accepted','running') AND EXISTS (
            SELECT 1 FROM oly_cell.admission_accounts a
            WHERE a.tenant_id=NEW.tenant_id AND a.partition_id=NEW.partition_id
              AND a.principal_id=NEW.principal_id);
        NEW.admission_bytes := CASE WHEN NEW.admission_metered THEN 0 END;
    END IF;
    RETURN NEW;
END $$;
CREATE OR REPLACE TRIGGER receipt_admission_marker BEFORE INSERT OR UPDATE OF admission_metered, admission_bytes
    ON oly_cell.receipts FOR EACH ROW EXECUTE FUNCTION oly_cell.mark_admission();

CREATE OR REPLACE FUNCTION oly_cell.account_admission() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'INSERT' THEN
        UPDATE oly_cell.admission_accounts SET pending=pending+1
        WHERE tenant_id=NEW.tenant_id AND partition_id=NEW.partition_id
          AND principal_id=NEW.principal_id AND pending < max_pending;
        IF NOT FOUND THEN RAISE EXCEPTION 'cell.admission_quota_exhausted'; END IF;
    ELSIF OLD.state IN ('accepted','running') AND NEW.state NOT IN ('accepted','running') THEN
        UPDATE oly_cell.admission_accounts SET pending=pending-1,
            pending_bytes=pending_bytes-coalesce(OLD.admission_bytes,0)
        WHERE tenant_id=OLD.tenant_id AND partition_id=OLD.partition_id
          AND principal_id=OLD.principal_id AND pending > 0
          AND pending_bytes >= coalesce(OLD.admission_bytes,0);
        IF NOT FOUND THEN RAISE EXCEPTION 'cell.admission_counter_inconsistent'; END IF;
    END IF;
    RETURN NEW;
END $$;

-- AFTER INSERT observes only rows actually inserted. Serialize on the receipt
-- before updating its account. Tasks emitted by a terminal commit never match.
CREATE FUNCTION oly_cell.account_admission_input() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE
    principal bytea;
    command bytea;
    operation text;
    delta bigint;
    part integer;
BEGIN
    IF TG_TABLE_NAME = 'inbox' THEN
        principal := NEW.principal_id;
        command := NEW.command_id;
        operation := NEW.action;
        delta := octet_length(NEW.canonical_input);
    ELSE
        principal := NEW.origin_principal_id;
        command := NEW.origin_command_id;
        operation := NEW.origin_action;
        delta := octet_length(NEW.input);
    END IF;
    IF delta = 0 THEN RETURN NEW; END IF;
    UPDATE oly_cell.receipts SET admission_bytes=admission_bytes+delta
    WHERE tenant_id=NEW.tenant_id AND principal_id=principal AND stream_id=NEW.stream_id
      AND action=operation AND command_id=command AND state IN ('accepted','running')
      AND admission_bytes IS NOT NULL RETURNING partition_id INTO part;
    IF FOUND THEN
        UPDATE oly_cell.admission_accounts SET pending_bytes=pending_bytes+delta
        WHERE tenant_id=NEW.tenant_id AND partition_id=part AND principal_id=principal
          AND delta <= coalesce(max_pending_bytes,9223372036854775807)-pending_bytes;
        IF NOT FOUND THEN RAISE EXCEPTION 'cell.admission_quota_exhausted'; END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER inbox_admission_input AFTER INSERT ON oly_cell.inbox
    FOR EACH ROW WHEN (NEW.state IN ('accepted','running')) EXECUTE FUNCTION oly_cell.account_admission_input();
CREATE TRIGGER task_admission_input AFTER INSERT ON oly_cell.tasks
    FOR EACH ROW EXECUTE FUNCTION oly_cell.account_admission_input();

-- Task identity and input are already immutable under 0002. Protect inbox
-- inputs as well and prevent removing/replacing a live metered input.
CREATE FUNCTION oly_cell.guard_admission_input() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'UPDATE' THEN
        IF (NEW.tenant_id, NEW.principal_id, NEW.stream_id, NEW.action, NEW.command_id,
            NEW.input_schema, NEW.canonical_input) IS DISTINCT FROM
           (OLD.tenant_id, OLD.principal_id, OLD.stream_id, OLD.action, OLD.command_id,
            OLD.input_schema, OLD.canonical_input) OR
           (OLD.state NOT IN ('accepted','running') AND NEW.state IN ('accepted','running')) THEN
            RAISE EXCEPTION 'cell.admission_input_immutable';
        END IF;
        RETURN NEW;
    END IF;
    IF TG_TABLE_NAME = 'inbox' THEN
        PERFORM 1 FROM oly_cell.receipts WHERE tenant_id=OLD.tenant_id AND principal_id=OLD.principal_id
          AND stream_id=OLD.stream_id AND action=OLD.action AND command_id=OLD.command_id
          AND state IN ('accepted','running') AND admission_bytes IS NOT NULL FOR UPDATE;
    ELSE
        PERFORM 1 FROM oly_cell.receipts WHERE tenant_id=OLD.tenant_id AND principal_id=OLD.origin_principal_id
          AND stream_id=OLD.stream_id AND action=OLD.origin_action AND command_id=OLD.origin_command_id
          AND state IN ('accepted','running') AND admission_bytes IS NOT NULL FOR UPDATE;
    END IF;
    IF FOUND THEN RAISE EXCEPTION 'cell.admission_input_immutable'; END IF;
    RETURN OLD;
END $$;
CREATE TRIGGER inbox_admission_guard BEFORE UPDATE OR DELETE ON oly_cell.inbox
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_admission_input();
CREATE TRIGGER task_admission_guard BEFORE DELETE ON oly_cell.tasks
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_admission_input();

INSERT INTO oly_cell.schema_migrations(version,candidate) VALUES (14,'0014_admission_bytes');
COMMIT;
