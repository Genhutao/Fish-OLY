-- Candidate migration 0038_memory_shares, PostgreSQL 17+.
--
-- Dedicated cross-owner read capability ledger for F3 scoped memories. A share grant
-- binds grantor (memory owner) to one grantee principal inside one (tenant, world,
-- persona) with optional exact session narrowing, independent read (get/list) and
-- recall (recall/explain) permission bits, optional expiry and one-time revocation.
-- Grants are non-delegable (grantor is always the authenticated issuer in the store)
-- and read-only. Command identities plus request digests live on the row for exact
-- idempotent replay of issue and revoke without a second receipt table.
-- Triggers backstop direct SQL: identity/issue terms immutable, revocation is a single
-- all-or-nothing NULL -> non-NULL transition of the four revoke columns, no UPDATE on
-- settled rows, no DELETE, and TRUNCATE rejected. Additive only.
BEGIN;

DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=37
                   AND candidate='0037_director_autonomy_default_pause') THEN
        RAISE EXCEPTION 'memory shares requires migration 0037';
    END IF;
END $$;

CREATE TABLE oly_cell.memory_shares (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    grant_id oly_cell.id16 NOT NULL,
    grantor_id oly_cell.id16 NOT NULL,
    grantee_id oly_cell.id16 NOT NULL,
    persona_id oly_cell.id16 NOT NULL,
    session_id oly_cell.id16,
    permissions bigint NOT NULL CHECK (permissions IN (1, 2, 3)),
    issued_at_ms bigint NOT NULL CHECK (issued_at_ms >= 0),
    expires_at_ms bigint
        CHECK (expires_at_ms IS NULL OR expires_at_ms > issued_at_ms),
    revoked_at_ms bigint
        CHECK (revoked_at_ms IS NULL OR revoked_at_ms >= issued_at_ms),
    issue_command_id oly_cell.id16 NOT NULL,
    digest_version integer NOT NULL CHECK (digest_version > 0),
    digest_hash oly_cell.digest32 NOT NULL,
    revoke_command_id oly_cell.id16,
    revoke_digest_version integer
        CHECK (revoke_digest_version IS NULL OR revoke_digest_version > 0),
    revoke_digest_hash oly_cell.digest32,
    PRIMARY KEY (tenant_id, world_id, grant_id),
    CHECK (grantee_id <> grantor_id),
    CHECK ((revoked_at_ms IS NULL AND revoke_command_id IS NULL
            AND revoke_digest_version IS NULL AND revoke_digest_hash IS NULL)
        OR (revoked_at_ms IS NOT NULL AND revoke_command_id IS NOT NULL
            AND revoke_digest_version IS NOT NULL AND revoke_digest_hash IS NOT NULL)),
    UNIQUE (tenant_id, world_id, issue_command_id),
    UNIQUE (tenant_id, world_id, revoke_command_id)
);

CREATE INDEX memory_shares_grantor_list
    ON oly_cell.memory_shares(tenant_id, world_id, grantor_id, grant_id);
CREATE INDEX memory_shares_grantee_list
    ON oly_cell.memory_shares(tenant_id, world_id, grantee_id, grant_id);

CREATE FUNCTION oly_cell.guard_memory_share() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'memory.share_immutable';
    END IF;
    IF (NEW.tenant_id, NEW.world_id, NEW.grant_id, NEW.grantor_id, NEW.grantee_id,
        NEW.persona_id, NEW.session_id, NEW.permissions, NEW.issued_at_ms,
        NEW.expires_at_ms, NEW.issue_command_id, NEW.digest_version, NEW.digest_hash)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.grant_id, OLD.grantor_id, OLD.grantee_id,
        OLD.persona_id, OLD.session_id, OLD.permissions, OLD.issued_at_ms,
        OLD.expires_at_ms, OLD.issue_command_id, OLD.digest_version, OLD.digest_hash) THEN
        RAISE EXCEPTION 'memory.share_immutable';
    END IF;
    IF OLD.revoked_at_ms IS NOT NULL THEN
        IF NEW.revoked_at_ms IS DISTINCT FROM OLD.revoked_at_ms
           OR NEW.revoke_command_id IS DISTINCT FROM OLD.revoke_command_id
           OR NEW.revoke_digest_version IS DISTINCT FROM OLD.revoke_digest_version
           OR NEW.revoke_digest_hash IS DISTINCT FROM OLD.revoke_digest_hash THEN
            RAISE EXCEPTION 'memory.share_immutable';
        END IF;
    ELSIF NEW.revoked_at_ms IS NULL OR NEW.revoke_command_id IS NULL
          OR NEW.revoke_digest_version IS NULL OR NEW.revoke_digest_hash IS NULL THEN
        RAISE EXCEPTION 'memory.share_immutable';
    END IF;
    RETURN NEW;
END $$;

CREATE TRIGGER memory_shares_guard BEFORE UPDATE OR DELETE ON oly_cell.memory_shares
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_memory_share();
CREATE TRIGGER memory_shares_no_truncate BEFORE TRUNCATE ON oly_cell.memory_shares
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_memory_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (38, '0038_memory_shares');
COMMIT;
