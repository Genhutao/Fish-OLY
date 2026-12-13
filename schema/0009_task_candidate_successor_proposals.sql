-- Evidence-only, one-step successor proposals. No installation or head activation.
-- Apply after draining old writers/snapshots as required by migration 0008.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version = 8
                   AND candidate = '0008_task_candidate_prevention') THEN
        RAISE EXCEPTION 'task successor proposals require migration 0008';
    END IF;
END $$;

-- Bind the complete immutable root, including original evidence and predecessor ref.
ALTER TABLE oly_cell.task_install_candidates ADD CONSTRAINT task_candidate_successor_root_key
    UNIQUE (tenant_id, stream_id, partition_id, task_id, generation, attempt,
            original_payload_digest, candidate_id, batch_digest);
CREATE TABLE oly_cell.task_candidate_successor_proposals (
    tenant_id oly_cell.id16 NOT NULL,
    task_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    generation bigint NOT NULL CHECK (generation > 0),
    attempt bigint NOT NULL CHECK (attempt > 0),
    original_payload_digest oly_cell.digest32 NOT NULL,
    predecessor_id oly_cell.id16 NOT NULL,
    predecessor_batch_digest oly_cell.digest32 NOT NULL,
    candidate_id oly_cell.id16 NOT NULL,
    batch_digest oly_cell.digest32 NOT NULL,
    batch_bytes bytea NOT NULL CHECK (octet_length(batch_bytes) BETWEEN 1 AND 16777216),
    created_epoch bigint NOT NULL CHECK (created_epoch > 0),
    created_at_ms bigint NOT NULL DEFAULT oly_cell.wall_ms(),
    PRIMARY KEY (tenant_id, task_id, generation, attempt),
    FOREIGN KEY (tenant_id, stream_id, partition_id, task_id, generation, attempt,
                 original_payload_digest, predecessor_id, predecessor_batch_digest)
        REFERENCES oly_cell.task_install_candidates
            (tenant_id, stream_id, partition_id, task_id, generation, attempt,
             original_payload_digest, candidate_id, batch_digest),
    FOREIGN KEY (tenant_id, task_id, generation, attempt)
        REFERENCES oly_cell.task_result_journal(tenant_id, task_id, generation, attempt),
    FOREIGN KEY (tenant_id, stream_id, task_id)
        REFERENCES oly_cell.tasks(tenant_id, stream_id, task_id),
    FOREIGN KEY (tenant_id, stream_id, partition_id)
        REFERENCES oly_cell.stream_heads(tenant_id, stream_id, partition_id),
    CHECK (candidate_id <> predecessor_id AND batch_digest <> predecessor_batch_digest)
);

CREATE FUNCTION oly_cell.guard_task_candidate_successor_proposal() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    owner_row oly_cell.partitions%ROWTYPE;
    head_row oly_cell.stream_heads%ROWTYPE;
    task_row oly_cell.tasks%ROWTYPE;
    journal_row oly_cell.task_result_journal%ROWTYPE;
    root_row oly_cell.task_install_candidates%ROWTYPE;
    receipt_row oly_cell.receipts%ROWTYPE;
    permissions bigint;
BEGIN
    IF TG_OP <> 'INSERT' THEN RAISE EXCEPTION 'cell.successor_proposal_immutable'; END IF;
    -- Direct SQL may already own a later tuple. Never wait backwards on dependencies.
    SELECT * INTO owner_row FROM oly_cell.partitions
      WHERE partition_id=NEW.partition_id FOR SHARE NOWAIT;
    IF NOT FOUND OR owner_row.phase <> 'active' OR owner_row.owner_epoch <> NEW.created_epoch THEN
        RAISE EXCEPTION 'cell.stale_owner';
    END IF;
    SELECT * INTO head_row FROM oly_cell.stream_heads
      WHERE tenant_id=NEW.tenant_id AND stream_id=NEW.stream_id FOR UPDATE NOWAIT;
    IF NOT FOUND OR head_row.partition_id <> NEW.partition_id THEN
        RAISE EXCEPTION 'cell.task_scope_mismatch';
    END IF;
    IF head_row.lifecycle <> 'active' THEN RAISE EXCEPTION 'cell.lifecycle_denied'; END IF;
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
    SELECT * INTO root_row FROM oly_cell.task_install_candidates
      WHERE tenant_id=NEW.tenant_id AND task_id=NEW.task_id
        AND generation=NEW.generation AND attempt=NEW.attempt FOR UPDATE NOWAIT;
    IF NOT FOUND OR root_row.stream_id <> NEW.stream_id OR root_row.partition_id <> NEW.partition_id
       OR root_row.original_payload_digest <> NEW.original_payload_digest
       OR root_row.candidate_id <> NEW.predecessor_id OR root_row.batch_digest <> NEW.predecessor_batch_digest THEN
        RAISE EXCEPTION 'cell.candidate_conflict';
    END IF;
    IF root_row.prevented_at_ms IS NULL OR root_row.prevention_epoch IS NULL
       OR root_row.installed_at_ms IS NOT NULL OR root_row.confirmed_at_ms IS NOT NULL THEN
        RAISE EXCEPTION 'cell.successor_predecessor_not_prevented';
    END IF;
    IF NEW.candidate_id=root_row.candidate_id OR NEW.batch_digest=root_row.batch_digest
       OR NEW.batch_bytes=root_row.batch_bytes THEN RAISE EXCEPTION 'cell.successor_proposal_conflict'; END IF;
    -- Stream barrier protects the immutable origin and current ACL, without a reverse receipt lock.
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
    NEW.created_at_ms := oly_cell.wall_ms();
    RETURN NEW;
END $$;
CREATE TRIGGER task_candidate_successor_proposal_immutable BEFORE INSERT OR UPDATE OR DELETE
    ON oly_cell.task_candidate_successor_proposals FOR EACH ROW
    EXECUTE FUNCTION oly_cell.guard_task_candidate_successor_proposal();

-- All schema-7/8 installation and permanent-prevention proofs remain unchanged.
INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (9, '0009_task_candidate_successor_proposals');
COMMIT;
