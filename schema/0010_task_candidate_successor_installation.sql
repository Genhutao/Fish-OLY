-- Explicit one-step successor activation and installation. Stop admission and drain
-- old writers, repeatable-read snapshots and prepared transactions before deployment.
-- Opaque OLYB bytes remain adapter evidence: SQL proves links, not all business DML.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=9
                   AND candidate='0009_task_candidate_successor_proposals') THEN
        RAISE EXCEPTION 'task successor installation requires migration 0009';
    END IF;
END $$;
ALTER TABLE oly_cell.task_candidate_successor_proposals
    ADD CONSTRAINT task_successor_proposal_activation_key UNIQUE
    (tenant_id,stream_id,partition_id,task_id,generation,attempt,original_payload_digest,
     predecessor_id,predecessor_batch_digest,candidate_id,batch_digest);
CREATE TABLE oly_cell.task_candidate_successor_activations (
    tenant_id oly_cell.id16 NOT NULL,
    task_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    generation bigint NOT NULL CHECK (generation>0),
    attempt bigint NOT NULL CHECK (attempt>0),
    original_payload_digest oly_cell.digest32 NOT NULL,
    predecessor_id oly_cell.id16 NOT NULL,
    predecessor_batch_digest oly_cell.digest32 NOT NULL,
    candidate_id oly_cell.id16 NOT NULL,
    batch_digest oly_cell.digest32 NOT NULL,
    activation_epoch bigint NOT NULL CHECK (activation_epoch>0),
    activated_at_ms bigint NOT NULL DEFAULT oly_cell.wall_ms(),
    installed_epoch bigint,
    installed_at_ms bigint,
    installed_principal_id oly_cell.id16,
    installed_action text COLLATE "C",
    installed_command_id oly_cell.id16,
    installed_request_digest oly_cell.digest32,
    confirmed_at_ms bigint,
    PRIMARY KEY (tenant_id,task_id,generation,attempt),
    FOREIGN KEY (tenant_id,stream_id,partition_id,task_id,generation,attempt,
                 original_payload_digest,predecessor_id,predecessor_batch_digest,candidate_id,batch_digest)
      REFERENCES oly_cell.task_candidate_successor_proposals
        (tenant_id,stream_id,partition_id,task_id,generation,attempt,original_payload_digest,
         predecessor_id,predecessor_batch_digest,candidate_id,batch_digest),
    FOREIGN KEY (tenant_id,installed_principal_id,stream_id,installed_action,installed_command_id)
      REFERENCES oly_cell.receipts(tenant_id,principal_id,stream_id,action,command_id),
    CHECK ((installed_epoch IS NULL AND installed_at_ms IS NULL AND installed_principal_id IS NULL
            AND installed_action IS NULL AND installed_command_id IS NULL
            AND installed_request_digest IS NULL AND confirmed_at_ms IS NULL)
        OR (installed_epoch>0 AND installed_epoch IS NOT NULL AND installed_at_ms IS NOT NULL
            AND installed_principal_id IS NOT NULL AND installed_action IS NOT NULL
            AND installed_command_id IS NOT NULL AND installed_request_digest IS NOT NULL)),
    CHECK (confirmed_at_ms IS NULL OR installed_at_ms IS NOT NULL)
);

-- Current-table proof shared by every dependency event. The event tuple is only a
-- locator; queued NEW images must never prove state after SET CONSTRAINTS IMMEDIATE.
CREATE FUNCTION oly_cell.successor_prevention_valid(c oly_cell.task_install_candidates)
RETURNS boolean LANGUAGE sql VOLATILE AS $$
 SELECT c.prevented_at_ms IS NOT NULL AND c.prevention_epoch IS NOT NULL
   AND c.installed_at_ms IS NULL AND c.confirmed_at_ms IS NULL
   AND c.installed_principal_id IS NULL AND c.installed_action IS NULL
   AND c.installed_command_id IS NULL AND c.installed_request_digest IS NULL
   AND EXISTS (
    SELECT 1 FROM oly_cell.task_result_journal j
    JOIN oly_cell.tasks t ON t.tenant_id=j.tenant_id AND t.task_id=j.task_id
    JOIN oly_cell.receipts r ON r.tenant_id=t.tenant_id AND r.stream_id=t.stream_id
      AND r.principal_id=t.origin_principal_id AND r.action=t.origin_action
      AND r.command_id=t.origin_command_id
    WHERE j.tenant_id=c.tenant_id AND j.task_id=c.task_id
      AND j.stream_id=c.stream_id AND j.partition_id=c.partition_id
      AND j.generation=c.generation AND j.attempt=c.attempt
      AND j.payload_digest=c.original_payload_digest
      AND t.stream_id=c.stream_id AND t.partition_id=c.partition_id
      AND t.generation=c.generation AND t.attempt=c.attempt
      AND r.partition_id=c.partition_id
      AND ((j.installed_at_ms IS NULL AND t.state IN ('claimed','dispatching','unknown','result')
            AND r.terminal_at_ms IS NULL AND r.state NOT IN ('committed','denied','cancelled','failed')
            AND NOT EXISTS (SELECT 1 FROM oly_cell.task_candidate_successor_activations a
              WHERE a.tenant_id=c.tenant_id AND a.task_id=c.task_id
                AND a.generation=c.generation AND a.attempt=c.attempt AND a.installed_at_ms IS NOT NULL))
        OR (t.state='terminal' AND r.terminal_at_ms IS NOT NULL
            AND r.state IN ('committed','denied','cancelled','failed') AND NOT r.reconciliation_pending
            AND t.result=r.result AND j.installed_at_ms IS NOT NULL
            AND r.identity_version>0 AND r.issuer_generation>0 AND r.digest_version>0
            AND r.identity_authentication IS NOT NULL
            AND r.result_head_seq IS NOT NULL AND r.result_state_revision IS NOT NULL
            AND r.result_policy_revision IS NOT NULL AND r.result_acl_revision IS NOT NULL
            AND EXISTS (SELECT 1 FROM oly_cell.task_candidate_successor_activations a
              JOIN oly_cell.task_candidate_successor_proposals p
                ON (p.tenant_id,p.stream_id,p.partition_id,p.task_id,p.generation,p.attempt,
                    p.original_payload_digest,p.predecessor_id,p.predecessor_batch_digest,p.candidate_id,p.batch_digest)
                 = (a.tenant_id,a.stream_id,a.partition_id,a.task_id,a.generation,a.attempt,
                    a.original_payload_digest,a.predecessor_id,a.predecessor_batch_digest,a.candidate_id,a.batch_digest)
              WHERE (a.tenant_id,a.stream_id,a.partition_id,a.task_id,a.generation,a.attempt,
                     a.original_payload_digest,a.predecessor_id,a.predecessor_batch_digest)
                  = (c.tenant_id,c.stream_id,c.partition_id,c.task_id,c.generation,c.attempt,
                     c.original_payload_digest,c.candidate_id,c.batch_digest)
                AND a.installed_epoch>0 AND a.installed_at_ms IS NOT NULL
                AND (a.installed_principal_id,a.installed_action,a.installed_command_id,a.installed_request_digest)
                  = (j.installed_principal_id,j.installed_action,j.installed_command_id,j.installed_request_digest)
                AND (a.installed_principal_id,a.installed_action,a.installed_command_id,a.installed_request_digest)
                  = (r.principal_id,r.action,r.command_id,r.request_digest)))))
$$;

CREATE OR REPLACE FUNCTION oly_cell.prove_candidate_prevention() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE c oly_cell.task_install_candidates%ROWTYPE;
BEGIN
    -- Check the whole located stream, including dependencies changed since the event.
    FOR c IN SELECT x.* FROM oly_cell.task_install_candidates x
      WHERE x.tenant_id=NEW.tenant_id AND x.stream_id=NEW.stream_id
        AND x.prevented_at_ms IS NOT NULL
    LOOP
        IF oly_cell.successor_prevention_valid(c) IS NOT TRUE THEN
            IF NOT EXISTS (SELECT 1 FROM oly_cell.task_candidate_successor_activations a
              WHERE a.tenant_id=c.tenant_id AND a.task_id=c.task_id
                AND a.generation=c.generation AND a.attempt=c.attempt AND a.installed_at_ms IS NOT NULL) THEN
                RAISE EXCEPTION 'cell.candidate_never_install';
            END IF;
            RAISE EXCEPTION 'cell.successor_installation_unproven';
        END IF;
    END LOOP;
    RETURN NULL;
END $$;

CREATE FUNCTION oly_cell.guard_task_candidate_successor_activation() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    o oly_cell.partitions%ROWTYPE;
    h oly_cell.stream_heads%ROWTYPE;
    t oly_cell.tasks%ROWTYPE;
    j oly_cell.task_result_journal%ROWTYPE;
    c oly_cell.task_install_candidates%ROWTYPE;
    p oly_cell.task_candidate_successor_proposals%ROWTYPE;
    r oly_cell.receipts%ROWTYPE;
    epoch bigint;
    permissions bigint;
BEGIN
    IF TG_OP='DELETE' THEN RAISE EXCEPTION 'cell.successor_activation_conflict'; END IF;
    IF TG_OP='INSERT' THEN
        IF NEW.installed_epoch IS NOT NULL OR NEW.installed_at_ms IS NOT NULL
           OR NEW.installed_principal_id IS NOT NULL OR NEW.installed_action IS NOT NULL
           OR NEW.installed_command_id IS NOT NULL OR NEW.installed_request_digest IS NOT NULL
           OR NEW.confirmed_at_ms IS NOT NULL THEN RAISE EXCEPTION 'cell.successor_activation_conflict'; END IF;
        epoch := NEW.activation_epoch;
    ELSE
        IF (NEW.tenant_id,NEW.task_id,NEW.stream_id,NEW.partition_id,NEW.generation,NEW.attempt,
            NEW.original_payload_digest,NEW.predecessor_id,NEW.predecessor_batch_digest,
            NEW.candidate_id,NEW.batch_digest,NEW.activation_epoch,NEW.activated_at_ms)
           IS DISTINCT FROM
           (OLD.tenant_id,OLD.task_id,OLD.stream_id,OLD.partition_id,OLD.generation,OLD.attempt,
            OLD.original_payload_digest,OLD.predecessor_id,OLD.predecessor_batch_digest,
            OLD.candidate_id,OLD.batch_digest,OLD.activation_epoch,OLD.activated_at_ms) THEN
            RAISE EXCEPTION 'cell.successor_activation_conflict';
        END IF;
        IF OLD.installed_at_ms IS NULL THEN
            IF NEW.installed_at_ms IS NULL OR NEW.installed_epoch IS NULL OR NEW.confirmed_at_ms IS NOT NULL THEN
                RAISE EXCEPTION 'cell.successor_activation_conflict';
            END IF;
            epoch := NEW.installed_epoch;
        ELSE
            IF OLD.confirmed_at_ms IS NOT NULL OR NEW.confirmed_at_ms IS NULL OR
               (NEW.installed_epoch,NEW.installed_at_ms,NEW.installed_principal_id,NEW.installed_action,
                NEW.installed_command_id,NEW.installed_request_digest) IS DISTINCT FROM
               (OLD.installed_epoch,OLD.installed_at_ms,OLD.installed_principal_id,OLD.installed_action,
                OLD.installed_command_id,OLD.installed_request_digest) THEN
                RAISE EXCEPTION 'cell.successor_activation_conflict';
            END IF;
        END IF;
    END IF;
    -- A direct UPDATE may own activation already. Every earlier lock is NOWAIT.
    SELECT * INTO o FROM oly_cell.partitions WHERE partition_id=NEW.partition_id FOR SHARE NOWAIT;
    IF NOT FOUND OR o.phase<>'active' OR (epoch IS NOT NULL AND o.owner_epoch<>epoch) THEN
        RAISE EXCEPTION 'cell.stale_owner';
    END IF;
    SELECT * INTO h FROM oly_cell.stream_heads
      WHERE tenant_id=NEW.tenant_id AND stream_id=NEW.stream_id FOR UPDATE NOWAIT;
    IF NOT FOUND OR h.partition_id<>NEW.partition_id THEN RAISE EXCEPTION 'cell.task_scope_mismatch'; END IF;
    IF h.lifecycle<>'active' THEN RAISE EXCEPTION 'cell.lifecycle_denied'; END IF;
    SELECT * INTO t FROM oly_cell.tasks WHERE tenant_id=NEW.tenant_id AND task_id=NEW.task_id FOR UPDATE NOWAIT;
    IF NOT FOUND OR (t.stream_id,t.partition_id,t.generation,t.attempt) IS DISTINCT FROM
       (NEW.stream_id,NEW.partition_id,NEW.generation,NEW.attempt) THEN RAISE EXCEPTION 'cell.task_scope_mismatch'; END IF;
    SELECT * INTO j FROM oly_cell.task_result_journal WHERE tenant_id=NEW.tenant_id AND task_id=NEW.task_id
      AND generation=NEW.generation AND attempt=NEW.attempt FOR UPDATE NOWAIT;
    IF NOT FOUND OR (j.stream_id,j.partition_id,j.payload_digest) IS DISTINCT FROM
       (NEW.stream_id,NEW.partition_id,NEW.original_payload_digest) THEN RAISE EXCEPTION 'cell.result_conflict'; END IF;
    SELECT * INTO c FROM oly_cell.task_install_candidates WHERE tenant_id=NEW.tenant_id AND task_id=NEW.task_id
      AND generation=NEW.generation AND attempt=NEW.attempt FOR UPDATE NOWAIT;
    IF NOT FOUND OR (c.stream_id,c.partition_id,c.original_payload_digest,c.candidate_id,c.batch_digest)
       IS DISTINCT FROM (NEW.stream_id,NEW.partition_id,NEW.original_payload_digest,NEW.predecessor_id,NEW.predecessor_batch_digest)
       OR c.prevented_at_ms IS NULL OR c.prevention_epoch IS NULL OR c.installed_at_ms IS NOT NULL
       OR c.confirmed_at_ms IS NOT NULL THEN RAISE EXCEPTION 'cell.successor_predecessor_not_prevented'; END IF;
    SELECT * INTO p FROM oly_cell.task_candidate_successor_proposals WHERE tenant_id=NEW.tenant_id AND task_id=NEW.task_id
      AND generation=NEW.generation AND attempt=NEW.attempt FOR UPDATE NOWAIT;
    IF NOT FOUND OR (p.stream_id,p.partition_id,p.original_payload_digest,p.predecessor_id,
       p.predecessor_batch_digest,p.candidate_id,p.batch_digest) IS DISTINCT FROM
       (NEW.stream_id,NEW.partition_id,NEW.original_payload_digest,NEW.predecessor_id,
        NEW.predecessor_batch_digest,NEW.candidate_id,NEW.batch_digest) THEN
        RAISE EXCEPTION 'cell.successor_activation_conflict'; END IF;
    SELECT * INTO r FROM oly_cell.receipts WHERE tenant_id=t.tenant_id AND stream_id=t.stream_id
      AND principal_id=t.origin_principal_id AND action=t.origin_action AND command_id=t.origin_command_id;
    IF NOT FOUND OR r.partition_id<>NEW.partition_id THEN RAISE EXCEPTION 'cell.successor_installation_unproven'; END IF;
    SELECT a.permissions INTO permissions FROM oly_cell.acl a WHERE a.tenant_id=t.tenant_id
      AND a.stream_id=t.stream_id AND a.principal_id=t.origin_principal_id;
    IF NOT FOUND OR r.required_permissions IS NULL OR r.required_permissions<=0 OR permissions<0
       OR (permissions & r.required_permissions)<>r.required_permissions THEN RAISE EXCEPTION 'cell.permission_denied'; END IF;
    IF epoch IS NOT NULL THEN
        IF t.state NOT IN ('claimed','dispatching','unknown','result') OR j.installed_at_ms IS NOT NULL
           OR r.terminal_at_ms IS NOT NULL OR r.state IN ('committed','denied','cancelled','failed') THEN
            RAISE EXCEPTION 'cell.successor_installation_unproven'; END IF;
        IF TG_OP='UPDATE' AND (NEW.installed_principal_id,NEW.installed_action,NEW.installed_command_id,
           NEW.installed_request_digest) IS DISTINCT FROM
           (r.principal_id,r.action,r.command_id,r.request_digest) THEN
            RAISE EXCEPTION 'cell.successor_installation_unproven'; END IF;
        -- Publish even on INSERT: RR snapshots predating activation must fail the
        -- dependency stream lock, rather than discover a stale absence.
        UPDATE oly_cell.stream_heads SET state_revision=state_revision
          WHERE tenant_id=NEW.tenant_id AND stream_id=NEW.stream_id;
        IF TG_OP='INSERT' THEN NEW.activated_at_ms:=oly_cell.wall_ms();
        ELSE NEW.installed_at_ms:=oly_cell.wall_ms(); END IF;
    ELSE
        IF oly_cell.successor_prevention_valid(c) IS NOT TRUE THEN
            RAISE EXCEPTION 'cell.successor_installation_unproven'; END IF;
        NEW.confirmed_at_ms:=oly_cell.wall_ms();
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER task_candidate_successor_activation_guard BEFORE INSERT OR UPDATE OR DELETE
    ON oly_cell.task_candidate_successor_activations FOR EACH ROW
    EXECUTE FUNCTION oly_cell.guard_task_candidate_successor_activation();
CREATE CONSTRAINT TRIGGER task_candidate_successor_activation_proof AFTER INSERT OR UPDATE
    ON oly_cell.task_candidate_successor_activations DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.prove_candidate_prevention();

CREATE OR REPLACE FUNCTION oly_cell.guard_candidate_result_install() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE c oly_cell.task_install_candidates%ROWTYPE;
BEGIN
    IF NEW.installed_at_ms IS NULL THEN RETURN NEW; END IF;
    FOR c IN SELECT x.* FROM oly_cell.task_install_candidates x
      WHERE x.tenant_id=NEW.tenant_id AND x.task_id=NEW.task_id
        AND x.generation=NEW.generation AND x.attempt=NEW.attempt
    LOOP
        IF (c.stream_id,c.partition_id,c.original_payload_digest) IS DISTINCT FROM
           (NEW.stream_id,NEW.partition_id,NEW.payload_digest) THEN RAISE EXCEPTION 'cell.candidate_required'; END IF;
        IF c.prevented_at_ms IS NULL THEN
            IF c.installed_at_ms IS NULL OR
               (c.installed_principal_id,c.installed_action,c.installed_command_id,c.installed_request_digest)
               IS DISTINCT FROM (NEW.installed_principal_id,NEW.installed_action,NEW.installed_command_id,NEW.installed_request_digest) THEN
                RAISE EXCEPTION 'cell.candidate_required'; END IF;
        ELSIF NOT EXISTS (SELECT 1 FROM oly_cell.task_candidate_successor_activations a
          WHERE (a.tenant_id,a.stream_id,a.partition_id,a.task_id,a.generation,a.attempt,
                 a.original_payload_digest,a.predecessor_id,a.predecessor_batch_digest)
              = (c.tenant_id,c.stream_id,c.partition_id,c.task_id,c.generation,c.attempt,
                 c.original_payload_digest,c.candidate_id,c.batch_digest)
            AND a.installed_at_ms IS NOT NULL AND a.installed_epoch>0
            AND (a.installed_principal_id,a.installed_action,a.installed_command_id,a.installed_request_digest)
              = (NEW.installed_principal_id,NEW.installed_action,NEW.installed_command_id,NEW.installed_request_digest)) THEN
            RAISE EXCEPTION 'cell.candidate_never_install';
        END IF;
    END LOOP;
    RETURN NEW;
END $$;

CREATE OR REPLACE FUNCTION oly_cell.guard_prevented_candidate_dependency() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    c oly_cell.task_install_candidates%ROWTYPE;
    a oly_cell.task_candidate_successor_activations%ROWTYPE;
BEGIN
    -- Unconditional full-scope stream barrier, before discovery or mutable tests.
    PERFORM 1 FROM oly_cell.stream_heads WHERE tenant_id=OLD.tenant_id
      AND stream_id=OLD.stream_id FOR UPDATE NOWAIT;
    IF NOT FOUND THEN RAISE EXCEPTION 'cell.stream_missing'; END IF;
    FOR c IN SELECT x.* FROM oly_cell.task_install_candidates x
      WHERE x.tenant_id=OLD.tenant_id AND x.stream_id=OLD.stream_id
      ORDER BY x.task_id,x.generation,x.attempt FOR UPDATE NOWAIT
    LOOP
        -- Do not filter on mutable prevention/installation flags in lock predicates.
        SELECT * INTO a FROM oly_cell.task_candidate_successor_activations
          WHERE tenant_id=c.tenant_id AND task_id=c.task_id
            AND generation=c.generation AND attempt=c.attempt FOR UPDATE NOWAIT;
        IF c.prevented_at_ms IS NULL THEN CONTINUE; END IF;
        IF TG_TABLE_NAME='receipts' THEN
            IF NOT EXISTS (SELECT 1 FROM oly_cell.tasks t WHERE t.tenant_id=c.tenant_id AND t.task_id=c.task_id
              AND t.origin_principal_id=OLD.principal_id AND t.origin_action=OLD.action
              AND t.origin_command_id=OLD.command_id) THEN CONTINUE; END IF;
        ELSIF c.task_id<>OLD.task_id OR c.generation<>OLD.generation OR c.attempt<>OLD.attempt THEN CONTINUE;
        END IF;
        IF TG_OP='DELETE' THEN RAISE EXCEPTION 'cell.candidate_never_install'; END IF;
        IF a.installed_at_ms IS NULL THEN
            IF TG_TABLE_NAME='tasks' THEN
                IF NEW.state NOT IN ('claimed','dispatching','unknown','result') THEN
                    RAISE EXCEPTION 'cell.candidate_never_install'; END IF;
            ELSIF TG_TABLE_NAME='receipts' THEN
                IF NEW.state IN ('committed','denied','cancelled','failed') OR NEW.terminal_at_ms IS NOT NULL THEN
                    RAISE EXCEPTION 'cell.candidate_never_install'; END IF;
            ELSE
                IF NEW.installed_at_ms IS NOT NULL THEN RAISE EXCEPTION 'cell.candidate_never_install'; END IF;
            END IF;
        END IF;
        IF TG_TABLE_NAME='tasks' THEN
            IF (NEW.tenant_id,NEW.task_id,NEW.stream_id,NEW.partition_id,NEW.generation,NEW.attempt,
                NEW.origin_principal_id,NEW.origin_action,NEW.origin_command_id) IS DISTINCT FROM
               (OLD.tenant_id,OLD.task_id,OLD.stream_id,OLD.partition_id,OLD.generation,OLD.attempt,
                OLD.origin_principal_id,OLD.origin_action,OLD.origin_command_id) THEN
                RAISE EXCEPTION 'cell.candidate_never_install'; END IF;
            IF NEW.state IN ('claimed','dispatching','unknown','result') AND a.installed_at_ms IS NULL THEN CONTINUE; END IF;
            -- result is the schema-required intermediate step from dispatching/unknown.
            IF NEW.state NOT IN ('result','terminal') THEN RAISE EXCEPTION 'cell.candidate_never_install'; END IF;
        ELSIF TG_TABLE_NAME='receipts' THEN
            IF (NEW.tenant_id,NEW.principal_id,NEW.stream_id,NEW.action,NEW.command_id,NEW.partition_id,
                NEW.identity_version,NEW.issuer_generation,NEW.issued_at_ms,NEW.admission_until_ms,
                NEW.identity_authentication,NEW.digest_version,NEW.request_digest) IS DISTINCT FROM
               (OLD.tenant_id,OLD.principal_id,OLD.stream_id,OLD.action,OLD.command_id,OLD.partition_id,
                OLD.identity_version,OLD.issuer_generation,OLD.issued_at_ms,OLD.admission_until_ms,
                OLD.identity_authentication,OLD.digest_version,OLD.request_digest) THEN
                RAISE EXCEPTION 'cell.candidate_never_install'; END IF;
            IF NEW.state NOT IN ('committed','denied','cancelled','failed') AND NEW.terminal_at_ms IS NULL
               AND a.installed_at_ms IS NULL THEN CONTINUE; END IF;
            IF NEW.state NOT IN ('committed','denied','cancelled','failed') OR NEW.terminal_at_ms IS NULL
               OR (NEW.principal_id,NEW.action,NEW.command_id,NEW.request_digest) IS DISTINCT FROM
                  (a.installed_principal_id,a.installed_action,a.installed_command_id,a.installed_request_digest) THEN
                RAISE EXCEPTION 'cell.successor_installation_unproven'; END IF;
        ELSE
            IF (NEW.tenant_id,NEW.task_id,NEW.stream_id,NEW.partition_id,NEW.generation,NEW.attempt,
                NEW.codec_version,NEW.payload,NEW.payload_digest) IS DISTINCT FROM
               (OLD.tenant_id,OLD.task_id,OLD.stream_id,OLD.partition_id,OLD.generation,OLD.attempt,
                OLD.codec_version,OLD.payload,OLD.payload_digest) THEN RAISE EXCEPTION 'cell.result_conflict'; END IF;
            IF NEW.installed_at_ms IS NULL AND a.installed_at_ms IS NULL THEN CONTINUE; END IF;
            IF NEW.installed_at_ms IS NULL OR
               (NEW.installed_principal_id,NEW.installed_action,NEW.installed_command_id,NEW.installed_request_digest)
               IS DISTINCT FROM (a.installed_principal_id,a.installed_action,a.installed_command_id,a.installed_request_digest) THEN
                RAISE EXCEPTION 'cell.successor_installation_unproven'; END IF;
        END IF;
        IF a.installed_at_ms IS NULL OR a.installed_epoch IS NULL OR
           (a.stream_id,a.partition_id,a.original_payload_digest,a.predecessor_id,a.predecessor_batch_digest)
           IS DISTINCT FROM (c.stream_id,c.partition_id,c.original_payload_digest,c.candidate_id,c.batch_digest) THEN
            RAISE EXCEPTION 'cell.candidate_never_install'; END IF;
    END LOOP;
    IF TG_OP='DELETE' THEN RETURN OLD; END IF;
    RETURN NEW;
END $$;

INSERT INTO oly_cell.schema_migrations(version,candidate)
VALUES (10,'0010_task_candidate_successor_installation');
COMMIT;
