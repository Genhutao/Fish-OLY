-- Candidate migration 0018_scenes, PostgreSQL 17+.
--
-- F2 scenes, co-location, presence leases, visitor grants and messages.
-- A scene belongs to exactly one world and is co-located in that world's
-- partition (partition_v1(tenant_id, world_id)); scenes are normalized rows here
-- rather than independent Cell streams. Control-plane changes (create/update,
-- lifecycle, visitor grant issue/revoke) are world control-stream commands that
-- also project into these tables. Data-plane enter/leave, heartbeat and message
-- writes operate directly on the scene rows after validating ownership of the
-- world's partition ACTIVE(epoch). Heartbeats update only scene_presence (no fact
-- stream write, no world stream head advance); expiry is evaluated from
-- expires_at_ms via scene_presence_expiry. Messages allocate their per-scene seq
-- under the scene row lock and never contend on the world stream head; each
-- message is append-only and records its command identity/digest for replay
-- detection. Additive only: existing worlds, streams and rows are untouched.
BEGIN;
DO $$ BEGIN
    IF NOT EXISTS (SELECT 1 FROM oly_cell.schema_migrations WHERE version=17
                   AND candidate='0017_world_roles') THEN
        RAISE EXCEPTION 'scenes requires migration 0017';
    END IF;
END $$;

-- Scene metadata is co-located with its world's partition. Identity, partition
-- and creation fields are immutable; title, capacity, lifecycle, revision,
-- next_message_seq and update audit fields may evolve.
CREATE TABLE oly_cell.scenes (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    scene_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL,
    title text COLLATE "C" NOT NULL
        CHECK (octet_length(title) BETWEEN 1 AND 200),
    capacity integer NOT NULL CHECK (capacity BETWEEN 1 AND 1024),
    lifecycle oly_cell.lifecycle NOT NULL DEFAULT 'active',
    revision bigint NOT NULL DEFAULT 1 CHECK (revision > 0),
    next_message_seq bigint NOT NULL DEFAULT 0 CHECK (next_message_seq >= 0),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    created_by oly_cell.id16 NOT NULL,
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= 0),
    updated_by oly_cell.id16 NOT NULL,
    PRIMARY KEY (tenant_id, world_id, scene_id),
    FOREIGN KEY (tenant_id, world_id)
        REFERENCES oly_cell.worlds(tenant_id, world_id) ON DELETE RESTRICT,
    CHECK (partition_id >= 0 AND partition_id < 65536
           AND partition_id = oly_cell.partition_v1(tenant_id, world_id))
);
CREATE INDEX scenes_created
    ON oly_cell.scenes(tenant_id, world_id, created_at_ms, scene_id);

-- One persistent participation row per (tenant, world, scene, principal). The
-- row is updated in place across leave and rejoin; it is never row-deleted.
-- join/left command identity and digest evidence pin the transition.
CREATE TABLE oly_cell.scene_participants (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    scene_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    state text COLLATE "C" NOT NULL DEFAULT 'present'
        CHECK (state IN ('present', 'left')),
    join_command_id oly_cell.id16 NOT NULL,
    join_digest_version bigint NOT NULL CHECK (join_digest_version > 0),
    join_digest_hash oly_cell.digest32 NOT NULL,
    joined_at_ms bigint NOT NULL CHECK (joined_at_ms >= 0),
    left_command_id oly_cell.id16,
    left_digest_version bigint
        CHECK (left_digest_version IS NULL OR left_digest_version > 0),
    left_digest_hash oly_cell.digest32,
    left_at_ms bigint CHECK (left_at_ms IS NULL OR left_at_ms >= 0),
    updated_at_ms bigint NOT NULL CHECK (updated_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, scene_id, principal_id),
    FOREIGN KEY (tenant_id, world_id, scene_id)
        REFERENCES oly_cell.scenes(tenant_id, world_id, scene_id)
        ON DELETE RESTRICT,
    CHECK (
        (state = 'present'
         AND left_command_id IS NULL
         AND left_digest_version IS NULL
         AND left_digest_hash IS NULL
         AND left_at_ms IS NULL)
        OR
        (state = 'left'
         AND left_command_id IS NOT NULL
         AND left_digest_version IS NOT NULL
         AND left_digest_hash IS NOT NULL
         AND left_at_ms IS NOT NULL
         AND left_at_ms >= joined_at_ms
         AND updated_at_ms >= left_at_ms)
    )
);

-- Active co-presence lease per participant. The heartbeat path atomically
-- advances generation/last_heartbeat_ms/expires_at_ms and records the winning
-- command identity/digest so same-command/same-digest retries can replay even
-- when the caller still carries the pre-heartbeat expected generation. Enter
-- leaves the heartbeat replay evidence NULL. Leave deletes the lease row.
-- Expired leases are hidden/filtered by expires_at_ms using the expiry index
-- and never require a fact-stream write or world head advance.
CREATE TABLE oly_cell.scene_presence (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    scene_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    generation bigint NOT NULL CHECK (generation > 0),
    last_heartbeat_ms bigint NOT NULL CHECK (last_heartbeat_ms >= 0),
    expires_at_ms bigint NOT NULL CHECK (expires_at_ms > last_heartbeat_ms),
    last_heartbeat_command_id oly_cell.id16,
    last_heartbeat_digest_version bigint
        CHECK (last_heartbeat_digest_version IS NULL
               OR last_heartbeat_digest_version > 0),
    last_heartbeat_digest_hash oly_cell.digest32,
    PRIMARY KEY (tenant_id, world_id, scene_id, principal_id),
    FOREIGN KEY (tenant_id, world_id, scene_id, principal_id)
        REFERENCES oly_cell.scene_participants
            (tenant_id, world_id, scene_id, principal_id) ON DELETE RESTRICT,
    CHECK (
        (last_heartbeat_command_id IS NULL
         AND last_heartbeat_digest_version IS NULL
         AND last_heartbeat_digest_hash IS NULL)
        OR
        (last_heartbeat_command_id IS NOT NULL
         AND last_heartbeat_digest_version IS NOT NULL
         AND last_heartbeat_digest_hash IS NOT NULL)
    )
);
CREATE INDEX scene_presence_expiry
    ON oly_cell.scene_presence(tenant_id, world_id, scene_id, expires_at_ms);

-- Visitor capability grants are scoped to one (tenant, world, scene) and one
-- principal. Permission bits are limited to scene view=bit0, enter=bit1,
-- speak=bit2 (mask 1..7). Grants are immutable except the one-way
-- NULL -> non-NULL revoked_at_ms transition; retained rows preserve history.
CREATE TABLE oly_cell.scene_visitor_grants (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    scene_id oly_cell.id16 NOT NULL,
    grant_id oly_cell.id16 NOT NULL,
    principal_id oly_cell.id16 NOT NULL,
    permissions bigint NOT NULL CHECK (permissions > 0 AND permissions <= 7),
    issued_by oly_cell.id16 NOT NULL,
    issued_at_ms bigint NOT NULL CHECK (issued_at_ms >= 0),
    expires_at_ms bigint
        CHECK (expires_at_ms IS NULL OR expires_at_ms > issued_at_ms),
    revoked_at_ms bigint
        CHECK (revoked_at_ms IS NULL OR revoked_at_ms >= issued_at_ms),
    PRIMARY KEY (tenant_id, world_id, grant_id),
    FOREIGN KEY (tenant_id, world_id, scene_id)
        REFERENCES oly_cell.scenes(tenant_id, world_id, scene_id)
        ON DELETE RESTRICT
);
CREATE INDEX scene_visitor_grants_active
    ON oly_cell.scene_visitor_grants(tenant_id, world_id, scene_id, principal_id)
    WHERE revoked_at_ms IS NULL;

-- Append-only per-scene messages. seq is allocated from scenes.next_message_seq
-- under the scene row lock; command_id/message_id are unique within the scene
-- so same-key/same-digest replays return the original message.
CREATE TABLE oly_cell.scene_messages (
    tenant_id oly_cell.id16 NOT NULL,
    world_id oly_cell.id16 NOT NULL,
    scene_id oly_cell.id16 NOT NULL,
    seq bigint NOT NULL CHECK (seq > 0),
    message_id oly_cell.id16 NOT NULL,
    sender_principal_id oly_cell.id16 NOT NULL,
    command_id oly_cell.id16 NOT NULL,
    digest_version bigint NOT NULL CHECK (digest_version > 0),
    digest_hash oly_cell.digest32 NOT NULL,
    body bytea NOT NULL CHECK (octet_length(body) <= 16384),
    created_at_ms bigint NOT NULL CHECK (created_at_ms >= 0),
    PRIMARY KEY (tenant_id, world_id, scene_id, seq),
    UNIQUE (tenant_id, world_id, scene_id, message_id),
    UNIQUE (tenant_id, world_id, scene_id, command_id),
    FOREIGN KEY (tenant_id, world_id, scene_id)
        REFERENCES oly_cell.scenes(tenant_id, world_id, scene_id)
        ON DELETE RESTRICT
);
CREATE INDEX scene_messages_sender
    ON oly_cell.scene_messages
        (tenant_id, world_id, scene_id, sender_principal_id, seq);

-- Scene metadata columns are fixed at creation. Lifecycle may switch between
-- active and frozen, or move from active/frozen to archived; archived is terminal.
CREATE FUNCTION oly_cell.guard_scene() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'scene.immutable';
    END IF;
    IF (NEW.tenant_id, NEW.world_id, NEW.scene_id, NEW.partition_id,
        NEW.created_at_ms, NEW.created_by)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.scene_id, OLD.partition_id,
        OLD.created_at_ms, OLD.created_by) THEN
        RAISE EXCEPTION 'scene.immutable';
    END IF;
    IF NEW.lifecycle <> OLD.lifecycle AND NOT (
        (OLD.lifecycle = 'active' AND NEW.lifecycle IN ('frozen', 'archived'))
        OR (OLD.lifecycle = 'frozen' AND NEW.lifecycle IN ('active', 'archived'))) THEN
        RAISE EXCEPTION 'scene.lifecycle_denied';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER scenes_guard BEFORE UPDATE OR DELETE ON oly_cell.scenes
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_scene();

-- Participant rows keep their full key and are never hard-deleted. While present
-- the join evidence is fixed; leaving records left evidence without rewriting the
-- join; rejoining from 'left' may install fresh join evidence and clear left
-- fields (the table CHECK enforces NULL/non-NULL shapes). A left row is otherwise
-- fixed, and repeated states may only refresh updated_at_ms.
CREATE FUNCTION oly_cell.guard_scene_participant() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'scene.participant_immutable';
    END IF;
    IF (NEW.tenant_id, NEW.world_id, NEW.scene_id, NEW.principal_id)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.scene_id, OLD.principal_id) THEN
        RAISE EXCEPTION 'scene.participant_immutable';
    END IF;
    IF OLD.state = 'left' AND NEW.state = 'present' THEN
        RETURN NEW;
    END IF;
    IF OLD.state = 'present' THEN
        IF (NEW.join_command_id, NEW.join_digest_version, NEW.join_digest_hash,
            NEW.joined_at_ms)
           IS DISTINCT FROM
           (OLD.join_command_id, OLD.join_digest_version, OLD.join_digest_hash,
            OLD.joined_at_ms) THEN
            RAISE EXCEPTION 'scene.participant_immutable';
        END IF;
    ELSE
        IF (NEW.join_command_id, NEW.join_digest_version, NEW.join_digest_hash,
            NEW.joined_at_ms, NEW.left_command_id, NEW.left_digest_version,
            NEW.left_digest_hash, NEW.left_at_ms)
           IS DISTINCT FROM
           (OLD.join_command_id, OLD.join_digest_version, OLD.join_digest_hash,
            OLD.joined_at_ms, OLD.left_command_id, OLD.left_digest_version,
            OLD.left_digest_hash, OLD.left_at_ms) THEN
            RAISE EXCEPTION 'scene.participant_immutable';
        END IF;
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER scene_participants_guard
    BEFORE UPDATE OR DELETE ON oly_cell.scene_participants
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_scene_participant();

-- Presence keys are immutable on UPDATE; rows may be deleted by leave or lease
-- expiry cleanup and reinserted later.
CREATE FUNCTION oly_cell.guard_scene_presence() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF (NEW.tenant_id, NEW.world_id, NEW.scene_id, NEW.principal_id)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.scene_id, OLD.principal_id) THEN
        RAISE EXCEPTION 'scene.presence_immutable';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER scene_presence_guard
    BEFORE UPDATE ON oly_cell.scene_presence
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_scene_presence();

-- Only revoked_at_ms may move, and only once from NULL to a timestamp. Un-revoking
-- or rewriting any issued term is rejected; visitor grants are never deleted.
CREATE FUNCTION oly_cell.guard_scene_visitor_grant() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    IF TG_OP = 'DELETE' THEN
        RAISE EXCEPTION 'scene.visitor_grant_immutable';
    END IF;
    IF (NEW.tenant_id, NEW.world_id, NEW.scene_id, NEW.grant_id,
        NEW.principal_id, NEW.permissions, NEW.issued_by, NEW.issued_at_ms,
        NEW.expires_at_ms)
       IS DISTINCT FROM
       (OLD.tenant_id, OLD.world_id, OLD.scene_id, OLD.grant_id,
        OLD.principal_id, OLD.permissions, OLD.issued_by, OLD.issued_at_ms,
        OLD.expires_at_ms) THEN
        RAISE EXCEPTION 'scene.visitor_grant_immutable';
    END IF;
    IF OLD.revoked_at_ms IS NOT NULL THEN
        IF NEW.revoked_at_ms IS DISTINCT FROM OLD.revoked_at_ms THEN
            RAISE EXCEPTION 'scene.visitor_grant_immutable';
        END IF;
    ELSIF NEW.revoked_at_ms IS NULL THEN
        RAISE EXCEPTION 'scene.visitor_grant_immutable';
    END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER scene_visitor_grants_guard
    BEFORE UPDATE OR DELETE ON oly_cell.scene_visitor_grants
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_scene_visitor_grant();

-- Scene messages are append-only immutable evidence.
CREATE FUNCTION oly_cell.guard_scene_message_immutable() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'scene.message_immutable';
END $$;
CREATE TRIGGER scene_messages_immutable
    BEFORE UPDATE OR DELETE ON oly_cell.scene_messages
    FOR EACH ROW EXECUTE FUNCTION oly_cell.guard_scene_message_immutable();

-- TRUNCATE bypasses row triggers; protect every scene table. scene_presence
-- still permits ordinary DELETE for leave/expiry cleanup.
CREATE FUNCTION oly_cell.guard_scene_truncate() RETURNS trigger
LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'scene.truncate_denied';
END $$;
CREATE TRIGGER scenes_no_truncate BEFORE TRUNCATE ON oly_cell.scenes
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_scene_truncate();
CREATE TRIGGER scene_participants_no_truncate BEFORE TRUNCATE
    ON oly_cell.scene_participants
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_scene_truncate();
CREATE TRIGGER scene_presence_no_truncate BEFORE TRUNCATE
    ON oly_cell.scene_presence
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_scene_truncate();
CREATE TRIGGER scene_visitor_grants_no_truncate BEFORE TRUNCATE
    ON oly_cell.scene_visitor_grants
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_scene_truncate();
CREATE TRIGGER scene_messages_no_truncate BEFORE TRUNCATE
    ON oly_cell.scene_messages
    FOR EACH STATEMENT EXECUTE FUNCTION oly_cell.guard_scene_truncate();

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (18, '0018_scenes');
COMMIT;
