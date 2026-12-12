-- Controlled authority provisioning. Old issuer rows stay unverified (NULL).
-- Fingerprints are domain-separated hashes computed locally; no secret enters SQL.
BEGIN;

ALTER TABLE oly_cell.identity_issuers
    ADD COLUMN key_fingerprint bytea
    CHECK (key_fingerprint IS NULL OR octet_length(key_fingerprint) = 32);

-- A row exists only if the whole partition/issuer/quota transaction committed.
-- Keep these claims durably: deleting one would reopen its command identity.
CREATE TABLE oly_cell.authority_provisions (
    tenant_id oly_cell.id16 NOT NULL,
    partition_id integer NOT NULL CHECK (partition_id >= 0 AND partition_id < 65536),
    command_id oly_cell.id16 NOT NULL,
    digest_version integer NOT NULL CHECK (digest_version = 1),
    request_digest bytea NOT NULL CHECK (octet_length(request_digest) = 32),
    provisioned_at_ms bigint NOT NULL DEFAULT oly_cell.wall_ms(),
    PRIMARY KEY (tenant_id, partition_id, command_id)
);

INSERT INTO oly_cell.schema_migrations(version, candidate)
VALUES (5, '0005_authority_provision');

COMMIT;
