-- Candidate migration 0017_world_roles, PostgreSQL 17+.
--
-- First-class World/Role/Permission projection. A world's control stream is the
-- Cell stream whose stream_id equals the 16-byte world_id in
-- partition_v1(tenant_id, world_id); oly_cell.worlds references that stream head.
-- World owners implicitly hold every defined world permission. Role policies are
-- immutable, append-only revisions, and every grant pins the exact
-- (role_name, role_revision) it was issued against, so later role revisions never
-- silently rewrite existing grants. Grants are immutable except for the one-way
-- NULL -> non-NULL revoked_at_ms transition; recursive revocation is performed
-- transactionally by the store in the same commit. Triggers backstop direct SQL:
-- no role/grant deletes or rewrites, no un-revoking, no removal of the last owner,
-- and only legal world lifecycle transitions (active <-> frozen, or -> archived).
-- Additive only: existing streams and rows are untouched.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=16
                   AND candidate='0016_command_deadline_expiry') THEN
        RAISE EXCEPTION 'world roles requires migration 0016';
    END IF;
END $$;

-- Canonical world metadata is immutable after creation; only lifecycle moves.
-- The unique partition tuple also mirrors the control stream's partition binding.
CREATE TABLE oly_cell.worlds (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    canon bytea NOT NULL CHECK (octet_length(canon) <= 4194304),
    canon_schema integer NOT NULL DEFAULT 1 CHECK (canon_schema > 0),
    canon_digest oly_cell.digest32 NOT NULL,
    lifecycle oly_cell.lifecycle NOT NULL DEFAULT 'active',
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    created_by oly_cell.id16 NOT NULL,
    PRIMARY KEY (tenant_id, world_id),
    FOREIGN KEY (tenant_id, world_id)
        REFERENCES oly_cell.stream_heads(tenant_id, stream_id),
    UNIQUE (tenant_id, world_id, partition_id),
    CHECK (partition_id >= 0 AND partition_id < 65536
           AND partition_id = oly_cell.partition_v1(tenant_id, world_id))
);

-- Owners implicitly hold every defined world permission. A world always keeps at
-- least one owner; rows are insert/delete-only (no in-place updates).
CREATE TABLE oly_cell.world_owners (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    granted_by oly_cell.id16 NOT NULL,
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, principal_id),
    FOREIGN KEY (tenant_id, world_id)
        REFERENCES oly_cell.worlds(tenant_id, world_id) ON DELETE RESTRICT
);

-- Role policies are immutable per revision; publishing a change inserts a new
-- revision rather than mutating an existing row. The 'owner' role name is reserved
-- because owners are tracked separately in world_owners.
CREATE TABLE oly_cell.world_roles (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    role_name text COLLATE "C" NOT NULL
        CHECK (role_name ~ '^[a-z][a-z0-9_.-]{0,63}$' AND role_name <> 'owner'),
    revision integer NOT NULL CHECK (revision > 0),
    permissions bigint NOT NULL
        CHECK (permissions > 0 AND permissions < (1::bigint << 62)),
    max_delegation_depth smallint NOT NULL DEFAULT 0
        CHECK (max_delegation_depth BETWEEN 0 AND 8),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    created_by oly_cell.id16 NOT NULL,
    PRIMARY KEY (tenant_id, world_id, role_name, revision),
    FOREIGN KEY (tenant_id, world_id)
        REFERENCES oly_cell.worlds(tenant_id, world_id) ON DELETE RESTRICT
);
CREATE INDEX world_roles_latest
    ON oly_cell.world_roles(tenant_id, world_id, role_name, revision DESC);

-- Grants pin a role revision so later role publications never change them. The
-- parent chain records bounded delegation; revoking a parent cascades to descendants
-- in the store's commit transaction while this table keeps historical revoked rows.
CREATE TABLE oly_cell.world_grants (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    grant_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    role_name text COLLATE "C" NOT NULL,
    role_revision integer NOT NULL CHECK (role_revision > 0),
    extra_permissions bigint NOT NULL DEFAULT 0
        CHECK (extra_permissions >= 0 AND extra_permissions < (1::bigint << 62)),
    parent_grant_id oly_cell.id16,
    delegation_depth smallint NOT NULL DEFAULT 0
        CHECK (delegation_depth BETWEEN 0 AND 8),
    remaining_delegation smallint NOT NULL DEFAULT 0
        CHECK (remaining_delegation BETWEEN 0 AND 8),
    granted_by oly_cell.id16 NOT NULL,
    issued_at_ms bigint NOT NULL CHECK (issued_at_ms >= 0),
    expires_at_ms bigint
        CHECK (expires_at_ms IS NULL OR expires_at_ms > issued_at_ms),
    revoked_at_ms bigint
        CHECK (revoked_at_ms IS NULL OR revoked_at_ms >= issued_at_ms),
    PRIMARY KEY (tenant_id, world_id, grant_id),
    FOREIGN KEY (tenant_id, world_id)
        REFERENCES oly_cell.worlds(tenant_id, world_id) ON DELETE RESTRICT,
    FOREIGN KEY (tenant_id, world_id, role_name, role_revision)
        REFERENCES oly_cell.world_roles(tenant_id, world_id, role_name, revision)
        ON DELETE RESTRICT,
    FOREIGN KEY (tenant_id, world_id, parent_grant_id)
        REFERENCES oly_cell.world_grants(tenant_id, world_id, grant_id)
        ON DELETE RESTRICT,
    CHECK (parent_grant_id IS NULL OR parent_grant_id <> grant_id)
);
CREATE INDEX world_grants_active
    ON oly_cell.world_grants(tenant_id, world_id, principal_id)
    WHERE revoked_at_ms IS NULL;
CREATE INDEX world_grants_parent
    ON oly_cell.world_grants(tenant_id, world_id, parent_grant_id)
    WHERE parent_grant_id IS NOT NULL AND revoked_at_ms IS NULL;

CREATE FUNCTION oly_cell.guard_world_role_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'world.role_immutable';
END $$;
CREATE TRIGGER world_roles_immutable BEFORE UPDATE OR DELETE ON oly_cell.world_roles
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_world_role_immutable();

-- Only revoked_at_ms may move, and only once from NULL to a timestamp. Un-revoking
-- or rewriting any issued term is rejected; the store cascades revocation itself.
CREATE FUNCTION oly_cell.guard_world_grant() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'world.grant_immutable';
    END IF;
    IF (NEW.tenant_id, NEW.world_id, NEW.grant_id, NEW.principal_id, NEW.role_name,
        NEW.role_revision, NEW.extra_permissions, NEW.parent_grant_id,
        NEW.delegation_depth, NEW.remaining_delegation, NEW.granted_by,
        NEW.issued_at_ms, NEW.expires_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.grant_id, OLD.principal_id, OLD.role_name,
        OLD.role_revision, OLD.extra_permissions, OLD.parent_grant_id,
        OLD.delegation_depth, OLD.remaining_delegation, OLD.granted_by,
        OLD.issued_at_ms, OLD.expires_at_ms) THEN
        RAISE EXCEPTION 'world.grant_immutable';
    END IF;
    IF OLD.revoked_at_ms IS NOT NULL THEN
        IF NEW.revoked_at_ms IS DISTINCT FROM OLD.revoked_at_ms THEN
            RAISE EXCEPTION 'world.grant_immutable';
        END IF;
    ELSIF NEW.revoked_at_ms IS NULL THEN
        RAISE EXCEPTION 'world.grant_immutable';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER world_grants_guard BEFORE UPDATE OR DELETE ON oly_cell.world_grants
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_world_grant();

-- Root grants have no parent and depth zero; delegated grants must reference an
-- active parent in the same world with matching depth and a non-null descendant
-- expiry no later than the parent's expiry.
CREATE FUNCTION oly_cell.guard_world_grant_insert() RETURNS trigger
LANGUAGE plpgsql AS $$
DECLARE
    parent oly_cell.world_grants;
    role_permissions bigint;
    role_max smallint;
    parent_role_permissions bigint;
    child_effective bigint;
    parent_effective bigint;
BEGIN
    SELECT permissions, max_delegation_depth INTO role_permissions, role_max
        FROM oly_cell.world_roles
        WHERE tenant_id = NEW.tenant_id AND world_id = NEW.world_id
          AND role_name = NEW.role_name AND revision = NEW.role_revision;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'world.role_not_found';
    END IF;
    IF NEW.remaining_delegation > role_max THEN
        RAISE EXCEPTION 'world.grant_parent_invalid';
    END IF;
    IF NEW.parent_grant_id IS NULL THEN
        IF NEW.delegation_depth <> 0 OR NEW.remaining_delegation <> role_max THEN
            RAISE EXCEPTION 'world.grant_parent_invalid';
        END IF;
        RETURN NEW;
    END IF;
    IF NEW.delegation_depth NOT BETWEEN 1 AND 8 THEN
        RAISE EXCEPTION 'world.grant_parent_invalid';
    END IF;
    SELECT * INTO parent FROM oly_cell.world_grants
        WHERE tenant_id = NEW.tenant_id AND world_id = NEW.world_id
          AND grant_id = NEW.parent_grant_id;
    IF NOT FOUND
       OR parent.revoked_at_ms IS NOT NULL
       OR parent.delegation_depth <> NEW.delegation_depth - 1
       OR parent.remaining_delegation <= 0
       OR NEW.remaining_delegation > parent.remaining_delegation - 1
       OR (parent.expires_at_ms IS NOT NULL AND
           (NEW.expires_at_ms IS NULL OR NEW.expires_at_ms > parent.expires_at_ms)) THEN
        RAISE EXCEPTION 'world.grant_parent_invalid';
    END IF;
    SELECT permissions INTO parent_role_permissions FROM oly_cell.world_roles
        WHERE tenant_id = parent.tenant_id AND world_id = parent.world_id
          AND role_name = parent.role_name AND revision = parent.role_revision;
    IF NOT FOUND THEN
        RAISE EXCEPTION 'world.grant_parent_invalid';
    END IF;
    child_effective := role_permissions | NEW.extra_permissions;
    parent_effective := parent_role_permissions | parent.extra_permissions;
    IF (child_effective & parent_effective) <> child_effective THEN
        RAISE EXCEPTION 'world.grant_parent_invalid';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER world_grants_insert_guard BEFORE INSERT ON oly_cell.world_grants
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_world_grant_insert();

-- A revoked parent must not leave active descendants after the statement/transaction.
CREATE FUNCTION oly_cell.guard_world_grant_cascade() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF OLD.revoked_at_ms IS NULL AND NEW.revoked_at_ms IS NOT NULL THEN
        IF EXISTS (
            WITH RECURSIVE descendants AS (
                SELECT grant_id FROM oly_cell.world_grants
                    WHERE tenant_id = NEW.tenant_id AND world_id = NEW.world_id
                      AND parent_grant_id = NEW.grant_id
                UNION ALL
                SELECT g.grant_id FROM oly_cell.world_grants g
                    JOIN descendants d ON g.parent_grant_id = d.grant_id
                    WHERE g.tenant_id = NEW.tenant_id AND g.world_id = NEW.world_id
            )
            SELECT 1 FROM oly_cell.world_grants g
                JOIN descendants d ON g.grant_id = d.grant_id
                WHERE g.revoked_at_ms IS NULL
        ) THEN
            RAISE EXCEPTION 'world.grant_cascade_required';
        END IF;
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER world_grants_cascade_guard
    AFTER UPDATE ON oly_cell.world_grants
    DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
    EXECUTE FUNCTION oly_cell.guard_world_grant_cascade();

-- Owner rows are immutable memberships. Serialize removal on the world row so two
-- concurrent deletes cannot both observe a surviving owner and remove the last one.
CREATE FUNCTION oly_cell.guard_world_owner() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'UPDATE' THEN
        RAISE EXCEPTION 'world.owner_immutable';
    END IF;
    PERFORM 1 FROM oly_cell.worlds
        WHERE tenant_id = OLD.tenant_id AND world_id = OLD.world_id
        FOR UPDATE;
    IF NOT EXISTS (
        SELECT 1 FROM oly_cell.world_owners
        WHERE tenant_id = OLD.tenant_id AND world_id = OLD.world_id
          AND principal_id <> OLD.principal_id
    ) THEN
        RAISE EXCEPTION 'world.last_owner';
    END IF;
    RETURN OLD;
END $$;
CREATE TRIGGER world_owners_last_guard BEFORE UPDATE OR DELETE ON oly_cell.world_owners
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_world_owner();

-- Row-level BEFORE triggers share one statement snapshot and cannot see another row
-- deleted in the same multi-row statement. Recheck at transaction end so deleting all
-- owners in one DELETE or through cascading DML still fails.
CREATE FUNCTION oly_cell.guard_world_owner_at_commit() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF NOT EXISTS (
        SELECT 1 FROM oly_cell.world_owners
        WHERE tenant_id = OLD.tenant_id AND world_id = OLD.world_id
    ) THEN
        RAISE EXCEPTION 'world.last_owner';
    END IF;
    RETURN NULL;
END $$;
CREATE CONSTRAINT TRIGGER world_owners_last_commit_guard
    AFTER DELETE ON oly_cell.world_owners
    DEFERRABLE INITIALLY DEFERRED FOR EACH ROW
    EXECUTE FUNCTION oly_cell.guard_world_owner_at_commit();

-- World metadata columns are fixed at creation. Lifecycle may switch between active
-- and frozen, or move from active/frozen to archived; archived is terminal.
CREATE FUNCTION oly_cell.guard_world() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'world.immutable';
    END IF;
    IF (NEW.tenant_id, NEW.world_id, NEW.partition_id, NEW.canon, NEW.canon_schema,
        NEW.canon_digest, NEW.created_at_ms, NEW.created_by)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.partition_id, OLD.canon, OLD.canon_schema,
        OLD.canon_digest, OLD.created_at_ms, OLD.created_by) THEN
        RAISE EXCEPTION 'world.immutable';
    END IF;
    IF NEW.lifecycle <> OLD.lifecycle AND NOT (
        (OLD.lifecycle = 'active' AND NEW.lifecycle IN ('frozen', 'archived'))
        OR (OLD.lifecycle = 'frozen' AND NEW.lifecycle IN ('active', 'archived'))) THEN
        RAISE EXCEPTION 'world.lifecycle_denied';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER worlds_guard BEFORE UPDATE OR DELETE ON oly_cell.worlds
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_world();

-- TRUNCATE bypasses row triggers; keep the immutable world projection non-truncatable.
CREATE FUNCTION oly_cell.guard_world_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'world.truncate_denied';
END $$;
CREATE TRIGGER worlds_no_truncate BEFORE TRUNCATE ON oly_cell.worlds
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_world_truncate();
CREATE TRIGGER world_owners_no_truncate BEFORE TRUNCATE ON oly_cell.world_owners
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_world_truncate();
CREATE TRIGGER world_roles_no_truncate BEFORE TRUNCATE ON oly_cell.world_roles
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_world_truncate();
CREATE TRIGGER world_grants_no_truncate BEFORE TRUNCATE ON oly_cell.world_grants
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_world_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (17, '0017_world_roles');
COMMIT;
