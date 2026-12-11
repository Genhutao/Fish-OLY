-- Candidate migration 0001_cell_kernel_v1, PostgreSQL 17+. N0 contract, NOT an
-- applied migration / production adapter / HA claim. ULIDs retain all 16 bytes.
-- Apply exactly once through the deployment migration runner, in one transaction.
BEGIN;
CREATE SCHEMA oly_cell;
CREATE TABLE oly_cell.schema_migrations (
    version integer PRIMARY KEY CHECK (version > 0),
    candidate text NOT NULL UNIQUE,
    applied_at timestamptz NOT NULL DEFAULT clock_timestamp()
);
CREATE DOMAIN oly_cell.id16 AS bytea
    CHECK (octet_length(VALUE) = 16 AND VALUE <> decode(repeat('00', 16), 'hex'));
CREATE DOMAIN oly_cell.digest32 AS bytea CHECK (octet_length(VALUE) = 32);
CREATE TYPE oly_cell.partition_phase AS ENUM ('active', 'sealed', 'copying', 'retired');
CREATE TYPE oly_cell.lifecycle AS ENUM ('active', 'frozen', 'archived');
CREATE TYPE oly_cell.command_state AS ENUM ('accepted', 'running', 'committed', 'denied', 'cancelled', 'failed');
CREATE TYPE oly_cell.task_state AS ENUM ('ready', 'claimed', 'dispatching', 'result', 'unknown', 'terminal');
CREATE TYPE oly_cell.outbox_state AS ENUM ('pending', 'dispatching', 'delivered', 'unknown', 'cancelled');
CREATE TYPE oly_cell.charge_state AS ENUM ('reserved', 'settled', 'released');

CREATE FUNCTION oly_cell.wall_ms() RETURNS bigint LANGUAGE sql VOLATILE AS $$
    SELECT floor(extract(epoch FROM clock_timestamp()) * 1000)::bigint
$$;
-- The low 16 bits of FNV-1a-64 can be computed without unsigned bigint overflow.
-- offset_basis & 65535 = 8997; prime & 65535 = 435. Same bytes/order as C++ v1.
CREATE FUNCTION oly_cell.partition_v1(tenant bytea, stream bytea) RETURNS integer
LANGUAGE plpgsql IMMUTABLE STRICT AS $$
DECLARE h integer := 8997; data bytea := tenant || stream; i integer;
BEGIN
    IF octet_length(tenant) <> 16 OR octet_length(stream) <> 16 THEN
        RAISE EXCEPTION 'complete 16-byte tenant/stream required';
    END IF;
    FOR i IN 0..31 LOOP h := ((h # get_byte(data, i)) * 435) % 65536; END LOOP;
    RETURN h;
END $$;
CREATE TABLE oly_cell.partitions (
    partition_id integer PRIMARY KEY CHECK (partition_id >= 0 AND partition_id < 65536),
    mapping_version integer NOT NULL DEFAULT 1 CHECK (mapping_version = 1),
    hash_algorithm text NOT NULL DEFAULT 'fnv1a64-tenant-stream-v1'
        CHECK (hash_algorithm = 'fnv1a64-tenant-stream-v1'),
    partition_count integer NOT NULL DEFAULT 65536 CHECK (partition_count = 65536),
    cell_id oly_cell.id16 NOT NULL,
    owner_epoch bigint NOT NULL CHECK (owner_epoch > 0),
    phase oly_cell.partition_phase NOT NULL DEFAULT 'sealed'
);
-- Keys are references to a protected keyring, never secrets or client-supplied times.
-- Verification keys / their archived proof must outlive the declared identity horizon.
CREATE TABLE oly_cell.identity_issuers (
    tenant_id oly_cell.id16 NOT NULL,
    generation bigint NOT NULL CHECK (generation > 0),
    key_reference text NOT NULL CHECK (length(key_reference) > 0),
    issue_from_ms bigint NOT NULL CHECK (issue_from_ms >= 0),
    issue_until_ms bigint NOT NULL,
    max_window_ms bigint NOT NULL CHECK (max_window_ms > 0),
    issuance_enabled boolean NOT NULL DEFAULT true,
    PRIMARY KEY (tenant_id, generation),
    CHECK (issue_until_ms > issue_from_ms)
);
CREATE TABLE oly_cell.stream_heads (
    tenant_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL REFERENCES oly_cell.partitions(partition_id),
    head_seq bigint NOT NULL DEFAULT 0 CHECK (head_seq >= 0),
    state_revision bigint NOT NULL DEFAULT 0 CHECK (state_revision >= 0),
    policy_revision bigint NOT NULL DEFAULT 0 CHECK (policy_revision >= 0),
    acl_revision bigint NOT NULL DEFAULT 0 CHECK (acl_revision >= 0),
    lifecycle oly_cell.lifecycle NOT NULL DEFAULT 'active',
    state_schema integer NOT NULL DEFAULT 1 CHECK (state_schema > 0),
    current_state bytea NOT NULL DEFAULT ''::bytea CHECK (octet_length(current_state) <= 4194304),
    PRIMARY KEY (tenant_id, stream_id),
    UNIQUE (tenant_id, stream_id, partition_id),
    CHECK (partition_id = oly_cell.partition_v1(tenant_id, stream_id))
);
CREATE TABLE oly_cell.facts (
    tenant_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    seq bigint NOT NULL CHECK (seq > 0),
    event_id oly_cell.id16 NOT NULL,
    origin_principal_id oly_cell.id16 NOT NULL,
    origin_action text COLLATE "C" NOT NULL,
    origin_command_id oly_cell.id16 NOT NULL,
    schema_version integer NOT NULL CHECK (schema_version > 0),
    kind text NOT NULL CHECK (length(kind) BETWEEN 1 AND 128),
    caused_by oly_cell.id16,
    payload bytea NOT NULL CHECK (octet_length(payload) <= 4194304),
    committed_at_ms bigint NOT NULL CHECK (committed_at_ms >= 0),
    PRIMARY KEY (tenant_id, stream_id, seq),
    UNIQUE (tenant_id, event_id),
    FOREIGN KEY (tenant_id, stream_id) REFERENCES oly_cell.stream_heads(tenant_id, stream_id)
);
CREATE TABLE oly_cell.acl (
    tenant_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    permissions bigint NOT NULL CHECK (permissions >= 0),
    revision bigint NOT NULL CHECK (revision > 0),
    PRIMARY KEY (tenant_id, stream_id, principal_id),
    FOREIGN KEY (tenant_id, stream_id) REFERENCES oly_cell.stream_heads(tenant_id, stream_id)
);
CREATE TABLE oly_cell.receipts (
    tenant_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL CHECK (action ~ '^[A-Za-z0-9_.-]{1,128}$'),
    command_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    identity_version integer NOT NULL CHECK (identity_version = 1),
    issuer_generation bigint NOT NULL,
    issued_at_ms bigint NOT NULL CHECK (issued_at_ms >= 0),
    admission_until_ms bigint NOT NULL,
    identity_authentication oly_cell.digest32 NOT NULL,
    digest_version integer NOT NULL CHECK (digest_version = 1),
    request_digest oly_cell.digest32 NOT NULL,
    state oly_cell.command_state NOT NULL,
    accepted_at_ms bigint NOT NULL CHECK (accepted_at_ms >= issued_at_ms),
    execution_deadline_ms bigint CHECK (execution_deadline_ms >= 0),
    terminal_at_ms bigint,
    retain_until_ms bigint,
    result_head_seq bigint CHECK (result_head_seq >= 0),
    result_state_revision bigint CHECK (result_state_revision >= 0),
    result_policy_revision bigint CHECK (result_policy_revision >= 0),
    result_acl_revision bigint CHECK (result_acl_revision >= 0),
    result_code text NOT NULL DEFAULT '',
    result bytea NOT NULL DEFAULT ''::bytea CHECK (octet_length(result) <= 4194304),
    reconciliation_pending boolean NOT NULL DEFAULT false,
    audit_hold boolean NOT NULL DEFAULT false,
    recovery_hold boolean NOT NULL DEFAULT false,
    PRIMARY KEY (tenant_id, principal_id, stream_id, action, command_id),
    UNIQUE (tenant_id, principal_id, stream_id, action, command_id, state),
    FOREIGN KEY (tenant_id, stream_id, partition_id)
        REFERENCES oly_cell.stream_heads(tenant_id, stream_id, partition_id),
    FOREIGN KEY (tenant_id, issuer_generation) REFERENCES oly_cell.identity_issuers(tenant_id, generation),
    CHECK (admission_until_ms > issued_at_ms AND accepted_at_ms < admission_until_ms),
    CHECK ((state IN ('accepted', 'running') AND terminal_at_ms IS NULL AND retain_until_ms IS NULL)
        OR (state IN ('committed', 'denied', 'cancelled', 'failed') AND terminal_at_ms IS NOT NULL
            AND retain_until_ms IS NOT NULL AND terminal_at_ms >= accepted_at_ms AND retain_until_ms >= terminal_at_ms)),
    CHECK ((result_head_seq IS NULL AND result_state_revision IS NULL AND result_policy_revision IS NULL AND result_acl_revision IS NULL)
        OR (result_head_seq IS NOT NULL AND result_state_revision IS NOT NULL AND result_policy_revision IS NOT NULL AND result_acl_revision IS NOT NULL))
);
CREATE INDEX receipts_gc ON oly_cell.receipts(retain_until_ms)
    WHERE state IN ('committed', 'denied', 'cancelled', 'failed') AND NOT reconciliation_pending;
CREATE TABLE oly_cell.inbox (
    tenant_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    action text COLLATE "C" NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    state oly_cell.command_state NOT NULL DEFAULT 'accepted',
    ready_at_ms bigint NOT NULL CHECK (ready_at_ms >= 0),
    input_schema integer NOT NULL CHECK (input_schema > 0),
    canonical_input bytea NOT NULL CHECK (octet_length(canonical_input) <= 1048576),
    generation bigint NOT NULL DEFAULT 1 CHECK (generation > 0),
    claim_until_ms bigint,
    PRIMARY KEY (tenant_id, principal_id, stream_id, action, command_id),
    FOREIGN KEY (tenant_id, principal_id, stream_id, action, command_id, state)
        REFERENCES oly_cell.receipts(tenant_id, principal_id, stream_id, action, command_id, state)
        DEFERRABLE INITIALLY DEFERRED,
    CHECK (state <> 'running' OR claim_until_ms IS NOT NULL)
);
CREATE INDEX inbox_ready ON oly_cell.inbox(ready_at_ms) WHERE state = 'accepted';
CREATE INDEX inbox_claims ON oly_cell.inbox(claim_until_ms) WHERE state = 'running';

CREATE TABLE oly_cell.quota_accounts (
    tenant_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL REFERENCES oly_cell.partitions(partition_id),
    principal_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL CHECK (length(unit) BETWEEN 1 AND 64),
    limit_amount bigint NOT NULL CHECK (limit_amount >= 0),
    used_amount bigint NOT NULL DEFAULT 0 CHECK (used_amount >= 0),
    reserved_amount bigint NOT NULL DEFAULT 0 CHECK (reserved_amount >= 0),
    PRIMARY KEY (tenant_id, partition_id, principal_id, unit),
    CHECK (used_amount <= limit_amount AND reserved_amount <= limit_amount - used_amount)
);
CREATE TABLE oly_cell.charge_reservations (
    tenant_id oly_cell.id16 NOT NULL,
    ticket_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    unit text COLLATE "C" NOT NULL,
    origin_principal_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    origin_action text COLLATE "C" NOT NULL,
    origin_command_id oly_cell.id16 NOT NULL,
    reserved_amount bigint NOT NULL CHECK (reserved_amount > 0),
    actual_amount bigint,
    state oly_cell.charge_state NOT NULL DEFAULT 'reserved',
    settled_at_ms bigint,
    PRIMARY KEY (tenant_id, ticket_id),
    UNIQUE (tenant_id, stream_id, ticket_id),
    FOREIGN KEY (tenant_id, partition_id, principal_id, unit)
        REFERENCES oly_cell.quota_accounts(tenant_id, partition_id, principal_id, unit),
    FOREIGN KEY (tenant_id, stream_id, partition_id)
        REFERENCES oly_cell.stream_heads(tenant_id, stream_id, partition_id),
    FOREIGN KEY (tenant_id, origin_principal_id, stream_id, origin_action, origin_command_id)
        REFERENCES oly_cell.receipts(tenant_id, principal_id, stream_id, action, command_id),
    CHECK ((state = 'reserved' AND actual_amount IS NULL AND settled_at_ms IS NULL)
        OR (state = 'settled' AND actual_amount IS NOT NULL AND actual_amount >= 0
            AND actual_amount <= reserved_amount AND settled_at_ms IS NOT NULL AND settled_at_ms >= 0)
        OR (state = 'released' AND actual_amount IS NULL AND settled_at_ms IS NOT NULL AND settled_at_ms >= 0))
);
CREATE INDEX charges_unresolved ON oly_cell.charge_reservations(tenant_id, stream_id) WHERE state = 'reserved';
CREATE TABLE oly_cell.tasks (
    tenant_id oly_cell.id16 NOT NULL,
    task_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    origin_principal_id oly_cell.id16 NOT NULL,
    origin_action text COLLATE "C" NOT NULL,
    origin_command_id oly_cell.id16 NOT NULL,
    state oly_cell.task_state NOT NULL DEFAULT 'ready',
    generation bigint NOT NULL DEFAULT 1 CHECK (generation > 0),
    attempt bigint NOT NULL DEFAULT 0 CHECK (attempt >= 0),
    ready_at_ms bigint NOT NULL CHECK (ready_at_ms >= 0),
    execution_deadline_ms bigint CHECK (execution_deadline_ms >= 0),
    claim_until_ms bigint,
    ticket_id oly_cell.id16,
    input_schema integer NOT NULL DEFAULT 1 CHECK (input_schema > 0),
    input bytea NOT NULL CHECK (octet_length(input) <= 4194304),
    result bytea,
    PRIMARY KEY (tenant_id, task_id),
    UNIQUE (tenant_id, stream_id, task_id),
    FOREIGN KEY (tenant_id, stream_id, partition_id)
        REFERENCES oly_cell.stream_heads(tenant_id, stream_id, partition_id),
    FOREIGN KEY (tenant_id, origin_principal_id, stream_id, origin_action, origin_command_id)
        REFERENCES oly_cell.receipts(tenant_id, principal_id, stream_id, action, command_id),
    FOREIGN KEY (tenant_id, stream_id, ticket_id) REFERENCES oly_cell.charge_reservations(tenant_id, stream_id, ticket_id),
    CHECK (state NOT IN ('claimed', 'dispatching') OR claim_until_ms IS NOT NULL)
);
CREATE INDEX tasks_due ON oly_cell.tasks(partition_id, ready_at_ms, task_id) WHERE state = 'ready';
CREATE INDEX tasks_claims ON oly_cell.tasks(partition_id, claim_until_ms) WHERE state IN ('claimed', 'dispatching');
CREATE INDEX tasks_origin ON oly_cell.tasks(tenant_id, origin_principal_id, stream_id, origin_action, origin_command_id);
CREATE TABLE oly_cell.task_attempts (
    tenant_id oly_cell.id16 NOT NULL,
    task_id oly_cell.id16 NOT NULL,
    attempt bigint NOT NULL CHECK (attempt > 0),
    generation bigint NOT NULL CHECK (generation > 0),
    state oly_cell.task_state NOT NULL CHECK (state IN ('dispatching', 'result', 'unknown', 'terminal')),
    supplier text NOT NULL,
    effect_key text COLLATE "C" NOT NULL CHECK (length(effect_key) BETWEEN 1 AND 256),
    supplier_supports_idempotency boolean NOT NULL DEFAULT false,
    dispatch_intent_at_ms bigint NOT NULL CHECK (dispatch_intent_at_ms >= 0),
    result bytea,
    usage_amount bigint CHECK (usage_amount >= 0),
    PRIMARY KEY (tenant_id, task_id, attempt),
    FOREIGN KEY (tenant_id, task_id) REFERENCES oly_cell.tasks(tenant_id, task_id)
);
CREATE TABLE oly_cell.outbox (
    tenant_id oly_cell.id16 NOT NULL,
    outbox_id oly_cell.id16 NOT NULL,
    stream_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    origin_principal_id oly_cell.id16 NOT NULL,
    origin_action text COLLATE "C" NOT NULL,
    origin_command_id oly_cell.id16 NOT NULL,
    task_id oly_cell.id16,
    generation bigint NOT NULL DEFAULT 1 CHECK (generation > 0),
    state oly_cell.outbox_state NOT NULL DEFAULT 'pending',
    effect_key text COLLATE "C" NOT NULL CHECK (length(effect_key) BETWEEN 1 AND 256),
    payload bytea NOT NULL CHECK (octet_length(payload) <= 4194304),
    claim_until_ms bigint,
    PRIMARY KEY (tenant_id, outbox_id),
    FOREIGN KEY (tenant_id, stream_id, partition_id)
        REFERENCES oly_cell.stream_heads(tenant_id, stream_id, partition_id),
    FOREIGN KEY (tenant_id, origin_principal_id, stream_id, origin_action, origin_command_id)
        REFERENCES oly_cell.receipts(tenant_id, principal_id, stream_id, action, command_id),
    FOREIGN KEY (tenant_id, stream_id, task_id) REFERENCES oly_cell.tasks(tenant_id, stream_id, task_id),
    CHECK (state <> 'dispatching' OR claim_until_ms IS NOT NULL)
);
CREATE INDEX outbox_pending ON oly_cell.outbox(partition_id, outbox_id) WHERE state = 'pending';
CREATE INDEX outbox_origin ON oly_cell.outbox(tenant_id, origin_principal_id, stream_id, origin_action, origin_command_id);

-- Lock order for ALL authority writers: partition SHARE -> stream UPDATE -> receipt
-- UPDATE -> quota accounts in (principal,unit) order -> tasks/outbox. The shared owner
-- lock allows unrelated streams to commit concurrently; ownership UPDATE/SEAL waits
-- for the transaction and excludes stale writers. Retain these locks until COMMIT.
CREATE FUNCTION oly_cell.lock_commit_scope(
    p_tenant oly_cell.id16, p_stream oly_cell.id16, p_epoch bigint,
    p_head bigint, p_state bigint, p_policy bigint, p_acl bigint,
    p_principal oly_cell.id16, p_required_permissions bigint
) RETURNS oly_cell.stream_heads LANGUAGE plpgsql AS $$
DECLARE owner oly_cell.partitions; head oly_cell.stream_heads; permissions bigint;
BEGIN
    SELECT * INTO STRICT owner FROM oly_cell.partitions
        WHERE partition_id = oly_cell.partition_v1(p_tenant, p_stream) FOR SHARE;
    IF owner.phase <> 'active' OR owner.owner_epoch <> p_epoch THEN
        RAISE EXCEPTION 'cell.stale_owner' USING ERRCODE = '40001';
    END IF;
    SELECT * INTO STRICT head FROM oly_cell.stream_heads
        WHERE tenant_id = p_tenant AND stream_id = p_stream FOR UPDATE;
    IF (head.head_seq, head.state_revision, head.policy_revision, head.acl_revision)
        IS DISTINCT FROM (p_head, p_state, p_policy, p_acl) THEN
        RAISE EXCEPTION 'cell.version_conflict' USING ERRCODE = '40001';
    END IF;
    IF head.lifecycle <> 'active' THEN RAISE EXCEPTION 'cell.lifecycle_denied'; END IF;
    SELECT a.permissions INTO permissions FROM oly_cell.acl a
        WHERE tenant_id = p_tenant AND stream_id = p_stream AND principal_id = p_principal;
    IF p_required_permissions IS NULL OR p_required_permissions <= 0 OR permissions IS NULL
        OR (permissions & p_required_permissions) <> p_required_permissions THEN
        RAISE EXCEPTION 'cell.permission_denied' USING ERRCODE = '42501';
    END IF;
    RETURN head;
END $$;

-- A head bump must cover precisely the new contiguous range, not just max(seq).
-- This index-range check is bounded by the batch; it does not scan historical facts.
CREATE FUNCTION oly_cell.check_head_append() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE n bigint;
BEGIN
    IF TG_OP = 'INSERT' THEN
        IF NEW.head_seq <> 0 THEN RAISE EXCEPTION 'new stream must start at sequence zero'; END IF;
        RETURN NEW;
    END IF;
    IF (NEW.tenant_id, NEW.stream_id, NEW.partition_id) IS DISTINCT FROM
       (OLD.tenant_id, OLD.stream_id, OLD.partition_id) THEN RAISE EXCEPTION 'immutable stream identity'; END IF;
    IF NEW.head_seq < OLD.head_seq OR NEW.head_seq - OLD.head_seq > 1024
        OR NEW.state_revision < OLD.state_revision OR NEW.policy_revision < OLD.policy_revision
        OR NEW.acl_revision < OLD.acl_revision THEN RAISE EXCEPTION 'invalid stream revision'; END IF;
    IF (NEW.current_state, NEW.lifecycle) IS DISTINCT FROM (OLD.current_state, OLD.lifecycle)
        AND NEW.state_revision <= OLD.state_revision THEN RAISE EXCEPTION 'state revision required'; END IF;
    IF NEW.lifecycle <> OLD.lifecycle AND NEW.policy_revision <= OLD.policy_revision THEN
        RAISE EXCEPTION 'policy revision required'; END IF;
    SELECT count(*) INTO n FROM oly_cell.facts WHERE tenant_id = NEW.tenant_id AND stream_id = NEW.stream_id
        AND seq > OLD.head_seq AND seq <= NEW.head_seq;
    IF n <> NEW.head_seq - OLD.head_seq THEN RAISE EXCEPTION 'noncontiguous fact append'; END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER head_append BEFORE INSERT OR UPDATE ON oly_cell.stream_heads
    FOR EACH ROW EXECUTE FUNCTION oly_cell.check_head_append();
CREATE FUNCTION oly_cell.check_fact_head() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE head bigint; r oly_cell.receipts;
BEGIN
    SELECT head_seq INTO STRICT head FROM oly_cell.stream_heads
        WHERE tenant_id = NEW.tenant_id AND stream_id = NEW.stream_id;
    IF NEW.seq > head THEN RAISE EXCEPTION 'fact not installed in stream head'; END IF;
    SELECT * INTO STRICT r FROM oly_cell.receipts WHERE tenant_id = NEW.tenant_id
        AND principal_id = NEW.origin_principal_id AND stream_id = NEW.stream_id
        AND action = NEW.origin_action AND command_id = NEW.origin_command_id;
    IF r.state <> 'committed' OR r.result_head_seq IS NULL OR NEW.seq > r.result_head_seq THEN
        RAISE EXCEPTION 'fact and committed result must install atomically';
    END IF;
    -- This is an insertion-time constraint rather than a permanent FK: historic facts
    -- retain command provenance without forcing detailed receipts to live forever.
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER fact_head AFTER INSERT ON oly_cell.facts DEFERRABLE INITIALLY DEFERRED
    FOR EACH ROW EXECUTE FUNCTION oly_cell.check_fact_head();
CREATE FUNCTION oly_cell.reject_fact_rewrite() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN RAISE EXCEPTION 'facts immutable; archival/retention requires a later migration'; END $$;
CREATE TRIGGER fact_immutable BEFORE UPDATE OR DELETE ON oly_cell.facts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.reject_fact_rewrite();

-- Accounting mutates the quota row in the SAME transaction as the business result.
-- Updating a terminal ticket is refused, including a second nominally identical debit.
CREATE FUNCTION oly_cell.account_charge() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'INSERT' THEN
        IF NEW.state <> 'reserved' THEN RAISE EXCEPTION 'reserve before settlement'; END IF;
        UPDATE oly_cell.quota_accounts SET reserved_amount = reserved_amount + NEW.reserved_amount
            WHERE tenant_id = NEW.tenant_id AND partition_id = NEW.partition_id
              AND principal_id = NEW.principal_id AND unit = NEW.unit
              AND NEW.reserved_amount <= limit_amount - used_amount - reserved_amount;
        IF NOT FOUND THEN RAISE EXCEPTION 'cell.quota_exhausted'; END IF;
    ELSE
        IF OLD.state <> 'reserved' OR NEW.state NOT IN ('settled', 'released')
            OR (NEW.tenant_id, NEW.ticket_id, NEW.partition_id, NEW.principal_id, NEW.unit,
                NEW.reserved_amount, NEW.origin_principal_id, NEW.stream_id, NEW.origin_action, NEW.origin_command_id)
            IS DISTINCT FROM (OLD.tenant_id, OLD.ticket_id, OLD.partition_id, OLD.principal_id, OLD.unit,
                OLD.reserved_amount, OLD.origin_principal_id, OLD.stream_id, OLD.origin_action, OLD.origin_command_id) THEN
            RAISE EXCEPTION 'immutable or already settled ticket';
        END IF;
        IF NEW.state = 'settled' AND (NEW.actual_amount IS NULL OR NEW.actual_amount < 0
            OR NEW.actual_amount > OLD.reserved_amount) THEN RAISE EXCEPTION 'explicit bounded usage required'; END IF;
        UPDATE oly_cell.quota_accounts
            SET reserved_amount = reserved_amount - OLD.reserved_amount,
                used_amount = used_amount + CASE WHEN NEW.state = 'settled' THEN NEW.actual_amount ELSE 0 END
            WHERE tenant_id = OLD.tenant_id AND partition_id = OLD.partition_id
                AND principal_id = OLD.principal_id AND unit = OLD.unit;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER charge_account BEFORE INSERT OR UPDATE ON oly_cell.charge_reservations
    FOR EACH ROW EXECUTE FUNCTION oly_cell.account_charge();

CREATE FUNCTION oly_cell.check_receipt_issue_window() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE issuer oly_cell.identity_issuers;
BEGIN
    SELECT * INTO STRICT issuer FROM oly_cell.identity_issuers
        WHERE tenant_id = NEW.tenant_id AND generation = NEW.issuer_generation FOR SHARE;
    IF NOT issuer.issuance_enabled OR NEW.issued_at_ms < issuer.issue_from_ms
        OR NEW.issued_at_ms >= issuer.issue_until_ms OR NEW.admission_until_ms <= NEW.issued_at_ms
        OR NEW.admission_until_ms - NEW.issued_at_ms > issuer.max_window_ms THEN
        RAISE EXCEPTION 'invalid issuer generation/window';
    END IF;
    -- Authentication remains in the adapter's protected keyring. The database supplies
    -- admission time; callers cannot backdate a new acceptance after restart or expiry.
    NEW.accepted_at_ms := oly_cell.wall_ms();
    IF NEW.accepted_at_ms < NEW.issued_at_ms OR NEW.accepted_at_ms >= NEW.admission_until_ms THEN
        RAISE EXCEPTION 'cell.identity_expired_or_future';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER receipt_issue_window BEFORE INSERT ON oly_cell.receipts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.check_receipt_issue_window();

CREATE FUNCTION oly_cell.guard_receipt() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'UPDATE' THEN
        IF (NEW.tenant_id, NEW.principal_id, NEW.stream_id, NEW.action, NEW.command_id,
            NEW.partition_id, NEW.identity_version, NEW.issuer_generation, NEW.issued_at_ms,
            NEW.admission_until_ms, NEW.identity_authentication, NEW.digest_version, NEW.request_digest, NEW.accepted_at_ms)
        IS DISTINCT FROM (OLD.tenant_id, OLD.principal_id, OLD.stream_id, OLD.action, OLD.command_id,
            OLD.partition_id, OLD.identity_version, OLD.issuer_generation, OLD.issued_at_ms,
            OLD.admission_until_ms, OLD.identity_authentication, OLD.digest_version, OLD.request_digest, OLD.accepted_at_ms) THEN
            RAISE EXCEPTION 'immutable command identity/digest/window';
        END IF;
        IF OLD.state IN ('committed', 'denied', 'cancelled', 'failed') AND
            (NEW.state, NEW.terminal_at_ms, NEW.result, NEW.result_code, NEW.result_head_seq,
             NEW.result_state_revision, NEW.result_policy_revision, NEW.result_acl_revision)
            IS DISTINCT FROM (OLD.state, OLD.terminal_at_ms, OLD.result, OLD.result_code, OLD.result_head_seq,
             OLD.result_state_revision, OLD.result_policy_revision, OLD.result_acl_revision) THEN
            RAISE EXCEPTION 'terminal receipt cannot change result';
        END IF;
        IF OLD.state = 'running' AND NEW.state = 'accepted' THEN RAISE EXCEPTION 'command state regression'; END IF;
        RETURN NEW;
    END IF;
    IF OLD.state IN ('accepted', 'running') OR OLD.reconciliation_pending OR OLD.audit_hold OR OLD.recovery_hold
        OR OLD.retain_until_ms IS NULL OR oly_cell.wall_ms() < OLD.retain_until_ms
        OR oly_cell.wall_ms() < OLD.admission_until_ms THEN RAISE EXCEPTION 'receipt retained'; END IF;
    IF EXISTS (SELECT 1 FROM oly_cell.tasks t WHERE t.tenant_id = OLD.tenant_id AND t.stream_id = OLD.stream_id
        AND t.origin_principal_id = OLD.principal_id AND t.origin_action = OLD.action
        AND t.origin_command_id = OLD.command_id AND (t.state <> 'terminal' OR EXISTS (
            SELECT 1 FROM oly_cell.task_attempts a WHERE a.tenant_id = t.tenant_id AND a.task_id = t.task_id
                AND a.state IN ('dispatching', 'unknown'))))
        OR EXISTS (SELECT 1 FROM oly_cell.charge_reservations c WHERE c.tenant_id = OLD.tenant_id
            AND c.stream_id = OLD.stream_id AND c.origin_principal_id = OLD.principal_id
            AND c.origin_action = OLD.action AND c.origin_command_id = OLD.command_id AND c.state = 'reserved')
        OR EXISTS (SELECT 1 FROM oly_cell.outbox o WHERE o.tenant_id = OLD.tenant_id AND o.stream_id = OLD.stream_id
            AND o.origin_principal_id = OLD.principal_id AND o.origin_action = OLD.action
            AND o.origin_command_id = OLD.command_id AND o.state NOT IN ('delivered', 'cancelled')) THEN
        RAISE EXCEPTION 'unresolved command dependencies';
    END IF;
    RETURN OLD;
END $$;
CREATE TRIGGER receipt_guard BEFORE UPDATE OR DELETE ON oly_cell.receipts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_receipt();

CREATE FUNCTION oly_cell.guard_issuer_generation() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF (NEW.tenant_id, NEW.generation, NEW.key_reference, NEW.issue_from_ms, NEW.issue_until_ms, NEW.max_window_ms)
        IS DISTINCT FROM (OLD.tenant_id, OLD.generation, OLD.key_reference, OLD.issue_from_ms, OLD.issue_until_ms, OLD.max_window_ms) THEN
        RAISE EXCEPTION 'issuer generation immutable; rotate into a new generation';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER issuer_generation BEFORE UPDATE ON oly_cell.identity_issuers
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_issuer_generation();

CREATE FUNCTION oly_cell.check_pending_inbox() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE current_state oly_cell.command_state;
BEGIN
    SELECT state INTO current_state FROM oly_cell.receipts WHERE tenant_id = NEW.tenant_id
        AND principal_id = NEW.principal_id AND stream_id = NEW.stream_id
        AND action = NEW.action AND command_id = NEW.command_id;
    IF current_state IN ('accepted', 'running') AND NOT EXISTS (SELECT 1 FROM oly_cell.inbox i
        WHERE i.tenant_id = NEW.tenant_id AND i.principal_id = NEW.principal_id AND i.stream_id = NEW.stream_id
            AND i.action = NEW.action AND i.command_id = NEW.command_id AND i.state = current_state) THEN
        RAISE EXCEPTION 'accepted command requires durable inbox in same transaction';
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER pending_inbox AFTER INSERT OR UPDATE ON oly_cell.receipts
    DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION oly_cell.check_pending_inbox();

CREATE FUNCTION oly_cell.guard_partition_epoch() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF NEW.partition_id <> OLD.partition_id OR NEW.mapping_version <> OLD.mapping_version
        OR NEW.hash_algorithm <> OLD.hash_algorithm OR NEW.partition_count <> OLD.partition_count THEN
        RAISE EXCEPTION 'partition mapping change requires migration';
    END IF;
    IF NEW.owner_epoch < OLD.owner_epoch OR
        ((NEW.cell_id <> OLD.cell_id OR (OLD.phase <> 'active' AND NEW.phase = 'active'))
            AND NEW.owner_epoch <= OLD.owner_epoch) THEN RAISE EXCEPTION 'owner epoch must advance'; END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER partition_epoch BEFORE UPDATE ON oly_cell.partitions
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_partition_epoch();

-- ACL changes serialize on the same stream row as commit validation. A zero row is
-- an explicit revocation; DELETE would remove the revision evidence and is refused.
CREATE FUNCTION oly_cell.guard_acl() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE current_revision bigint;
BEGIN
    IF TG_OP = 'DELETE' THEN RAISE EXCEPTION 'revoke with zero permissions'; END IF;
    SELECT acl_revision INTO STRICT current_revision FROM oly_cell.stream_heads
        WHERE tenant_id = NEW.tenant_id AND stream_id = NEW.stream_id FOR UPDATE;
    IF TG_OP = 'UPDATE' THEN
        IF (NEW.tenant_id, NEW.stream_id, NEW.principal_id) IS DISTINCT FROM
            (OLD.tenant_id, OLD.stream_id, OLD.principal_id) OR NEW.revision <= OLD.revision THEN
            RAISE EXCEPTION 'ACL identity immutable and revision must advance';
        END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER acl_guard BEFORE INSERT OR UPDATE OR DELETE ON oly_cell.acl
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_acl();
CREATE FUNCTION oly_cell.check_acl_revision() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE current_revision bigint;
BEGIN
    SELECT acl_revision INTO STRICT current_revision FROM oly_cell.stream_heads
        WHERE tenant_id = NEW.tenant_id AND stream_id = NEW.stream_id;
    IF current_revision <> NEW.revision THEN RAISE EXCEPTION 'ACL and head revision must commit together'; END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER acl_revision AFTER INSERT OR UPDATE ON oly_cell.acl
    DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION oly_cell.check_acl_revision();

CREATE FUNCTION oly_cell.guard_task_transition() RETURNS trigger LANGUAGE plpgsql AS $$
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
        (OLD.state = 'dispatching' AND NEW.state IN ('result', 'unknown')) OR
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
    IF OLD.state = 'terminal' AND NEW IS DISTINCT FROM OLD THEN RAISE EXCEPTION 'terminal task immutable'; END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER task_transition BEFORE UPDATE ON oly_cell.tasks
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_task_transition();
CREATE FUNCTION oly_cell.guard_attempt_transition() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE task oly_cell.tasks;
BEGIN
    SELECT * INTO STRICT task FROM oly_cell.tasks
        WHERE tenant_id = NEW.tenant_id AND task_id = NEW.task_id FOR UPDATE;
    IF TG_OP = 'INSERT' AND (NEW.generation <> task.generation OR NEW.attempt <> task.attempt
        OR task.state NOT IN ('claimed', 'dispatching') OR NEW.state <> 'dispatching') THEN
        RAISE EXCEPTION 'stale dispatch generation/attempt';
    END IF;
    IF TG_OP = 'UPDATE' THEN
        IF (NEW.tenant_id, NEW.task_id, NEW.attempt, NEW.generation, NEW.supplier, NEW.effect_key,
            NEW.supplier_supports_idempotency, NEW.dispatch_intent_at_ms) IS DISTINCT FROM
           (OLD.tenant_id, OLD.task_id, OLD.attempt, OLD.generation, OLD.supplier, OLD.effect_key,
            OLD.supplier_supports_idempotency, OLD.dispatch_intent_at_ms) THEN RAISE EXCEPTION 'immutable attempt identity'; END IF;
        IF NEW.state <> OLD.state AND NOT (
            (OLD.state = 'dispatching' AND NEW.state IN ('result', 'unknown')) OR
            (OLD.state = 'unknown' AND NEW.state IN ('result', 'terminal')) OR
            (OLD.state = 'result' AND NEW.state = 'terminal')) THEN RAISE EXCEPTION 'unsafe attempt transition'; END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER attempt_transition BEFORE INSERT OR UPDATE ON oly_cell.task_attempts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_attempt_transition();
CREATE FUNCTION oly_cell.guard_outbox_transition() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    IF (NEW.tenant_id, NEW.outbox_id, NEW.stream_id, NEW.partition_id, NEW.origin_principal_id,
        NEW.origin_action, NEW.origin_command_id, NEW.task_id, NEW.effect_key, NEW.payload)
        IS DISTINCT FROM (OLD.tenant_id, OLD.outbox_id, OLD.stream_id, OLD.partition_id, OLD.origin_principal_id,
        OLD.origin_action, OLD.origin_command_id, OLD.task_id, OLD.effect_key, OLD.payload)
        OR NEW.generation < OLD.generation THEN RAISE EXCEPTION 'immutable outbox identity/generation'; END IF;
    IF NEW.state <> OLD.state AND NOT (
        (OLD.state = 'pending' AND NEW.state IN ('dispatching', 'cancelled')) OR
        (OLD.state = 'dispatching' AND NEW.state IN ('delivered', 'unknown')) OR
        (OLD.state = 'unknown' AND NEW.state IN ('delivered', 'cancelled'))) THEN
        RAISE EXCEPTION 'unsafe outbox transition';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER outbox_transition BEFORE UPDATE ON oly_cell.outbox
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_outbox_transition();

-- Dependency deletion cannot be used to evade receipt GC blockers. The initial
-- retention protocol intentionally keeps all dependencies until their command's
-- terminal result horizon; later archival can replace this with verified anchors.
CREATE FUNCTION oly_cell.guard_dependency_delete() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE r oly_cell.receipts; t oly_cell.tasks;
    tenant oly_cell.id16; principal oly_cell.id16; stream oly_cell.id16;
    action_name text; command oly_cell.id16;
BEGIN
    IF TG_TABLE_NAME = 'task_attempts' THEN
        IF OLD.state <> 'terminal' THEN RAISE EXCEPTION 'unresolved attempt retained'; END IF;
        SELECT * INTO STRICT t FROM oly_cell.tasks WHERE tenant_id = OLD.tenant_id AND task_id = OLD.task_id;
        tenant := t.tenant_id; principal := t.origin_principal_id; stream := t.stream_id;
        action_name := t.origin_action; command := t.origin_command_id;
    ELSIF TG_TABLE_NAME = 'inbox' THEN
        IF OLD.state IN ('accepted', 'running') THEN RAISE EXCEPTION 'accepted inbox retained'; END IF;
        tenant := OLD.tenant_id; principal := OLD.principal_id; stream := OLD.stream_id;
        action_name := OLD.action; command := OLD.command_id;
    ELSE
        IF (TG_TABLE_NAME = 'tasks' AND OLD.state::text <> 'terminal')
            OR (TG_TABLE_NAME = 'charge_reservations' AND OLD.state::text = 'reserved')
            OR (TG_TABLE_NAME = 'outbox' AND OLD.state::text NOT IN ('delivered', 'cancelled')) THEN
            RAISE EXCEPTION 'unresolved work/charge retained';
        END IF;
        tenant := OLD.tenant_id; principal := OLD.origin_principal_id; stream := OLD.stream_id;
        action_name := OLD.origin_action; command := OLD.origin_command_id;
    END IF;
    SELECT * INTO STRICT r FROM oly_cell.receipts WHERE tenant_id = tenant AND principal_id = principal
        AND stream_id = stream AND action = action_name AND command_id = command FOR UPDATE;
    IF r.state IN ('accepted', 'running') OR r.reconciliation_pending OR r.audit_hold OR r.recovery_hold
        OR r.retain_until_ms IS NULL OR oly_cell.wall_ms() < r.retain_until_ms
        OR oly_cell.wall_ms() < r.admission_until_ms THEN RAISE EXCEPTION 'command dependencies retained'; END IF;
    RETURN OLD;
END $$;
CREATE TRIGGER inbox_delete BEFORE DELETE ON oly_cell.inbox
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_dependency_delete();
CREATE TRIGGER task_delete BEFORE DELETE ON oly_cell.tasks
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_dependency_delete();
CREATE TRIGGER attempt_delete BEFORE DELETE ON oly_cell.task_attempts
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_dependency_delete();
CREATE TRIGGER outbox_delete BEFORE DELETE ON oly_cell.outbox
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_dependency_delete();
CREATE TRIGGER charge_delete BEFORE DELETE ON oly_cell.charge_reservations
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_dependency_delete();

-- Atomic adapter protocol (ordinary application role must not bypass this protocol):
-- BEGIN; SET LOCAL synchronous_commit = 'on';
-- 1. Authenticate the HMAC under the trusted tenant issuer/keyring, never client times.
-- 2. Acquire owner SHARE and stream UPDATE locks in the order above. Look up the FULL
--    receipt key under lock BEFORE rejecting expiry: matching digest returns original
--    accepted/terminal result; mismatch refuses; an accepted command is never re-admitted.
-- 3. New acceptance uses wall_ms() and immutable issuance window; INSERT receipt+inbox
--    in this transaction. Direct short commands may insert a terminal receipt instead.
-- 4. For a business commit use lock_commit_scope; recheck current permissions and
--    lifecycle even for old accepted work. INSERT facts at head+1..head+N (N<=1024),
--    then UPDATE head/current-state/revisions. ACL writers lock the same stream row,
--    bump acl_revision, and write ACL with that revision. Never authorize from an index.
-- 5. INSERT tasks/outbox/reservations or settle tickets; UPDATE receipt AND inbox to
--    the SAME terminal state. Any failure rolls back all authority changes.
-- 6. COMMIT; acknowledge ONLY after local flush succeeds. On disconnect/timeout after
--    COMMIT return unknown, reconcile by original identity. A visible row does not prove
--    HA acknowledgement. This migration provides no HA or outbound dispatch authority.
-- Creation is a separate tenant-authorized transaction: owner SHARE, absent stream
-- insert with head=0, initial ACL, facts, head bump and receipt together. Tenant creation
-- policy and credential verification are adapter/application responsibilities.
-- Cross-Cell quota is NOT a shared account: allocate escrow into each partition first.
-- Notification is advisory. Due/claim indexes are recovery sources; actors are caches.
-- GC deletes resolved dependent rows and inbox before receipt in one guarded txn;
-- no terminal receipt deletion can stand in for authentic expiry proof. Do not delete
-- unknown attempts or reserved charges just to satisfy a foreign key.

INSERT INTO oly_cell.schema_migrations(version, candidate) VALUES (1, '0001_cell_kernel_v1');
COMMIT;
