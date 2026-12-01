-- MagmaNet — subscriber accounts: self-service credentials and bundle credits.
--
-- Turns a subscriber from "a MAC that bought something" into an account:
--
--   * one canonical login (MSISDN + password they choose), projected into
--     radius.radcheck as Crypt-Password so both the RouterOS login page and the
--     portal's server-side login work;
--   * purchases become credits on the account (magma_subscriptions rows in
--     status QUEUED or ACTIVE) that stack, are consumed FIFO, and keep the
--     subscriber online while one bundle hands over to the next;
--   * every byte charged is recorded in magma_usage_debits, so "where did my
--     20 GB go" is answerable.
--
-- Consumption policy (decided with the operator):
--   * FIFO — the oldest ACTIVE volume bundle is debited first;
--   * an ACTIVE unlimited package wins: volume bundles pause untouched while it
--     runs and resume when it expires;
--   * N devices share one pool: Simultaneous-Use comes from the plan's
--     device_limit and all of them debit the same balance.
--
-- Safe to run on a live database: every change is additive. The one exception
-- is the unique index on (business_id, msisdn), which will fail loudly if
-- duplicate accounts already exist — resolve those first:
--
--   SELECT business_id, msisdn, count(*), array_agg(id)
--     FROM magma_subscribers WHERE msisdn IS NOT NULL
--    GROUP BY 1,2 HAVING count(*) > 1;

BEGIN;

-- ---------------------------------------------------------------- credentials ---
ALTER TABLE magma_subscribers
    ADD COLUMN IF NOT EXISTS password_hash   TEXT,
    ADD COLUMN IF NOT EXISTS password_set_at TIMESTAMPTZ,
    ADD COLUMN IF NOT EXISTS failed_logins   SMALLINT NOT NULL DEFAULT 0,
    ADD COLUMN IF NOT EXISTS locked_until    TIMESTAMPTZ,
    ADD COLUMN IF NOT EXISTS otp_hash        TEXT,
    ADD COLUMN IF NOT EXISTS otp_expires_at  TIMESTAMPTZ,
    ADD COLUMN IF NOT EXISTS otp_attempts    SMALLINT NOT NULL DEFAULT 0;

CREATE UNIQUE INDEX IF NOT EXISTS magma_subscribers_msisdn_uniq
    ON magma_subscribers (business_id, msisdn)
 WHERE msisdn IS NOT NULL;

-- ------------------------------------------------------------------- bundles ---
ALTER TABLE magma_subscriptions
    ADD COLUMN IF NOT EXISTS remaining_mb   BIGINT,
    ADD COLUMN IF NOT EXISTS queue_position SMALLINT NOT NULL DEFAULT 0;

ALTER TABLE magma_subscriptions DROP CONSTRAINT IF EXISTS magma_subs_status_chk;
ALTER TABLE magma_subscriptions ADD CONSTRAINT magma_subs_status_chk
    CHECK (status IN ('PENDING','QUEUED','ACTIVE','EXPIRED','DEPLETED','SUSPENDED','CANCELLED'));

-- Backfill the new balance column from what the subscriptions already know.
UPDATE magma_subscriptions
   SET remaining_mb = GREATEST(0, COALESCE(purchased_mb, 0) - COALESCE(used_mb, 0))
 WHERE remaining_mb IS NULL
   AND purchased_mb IS NOT NULL;

CREATE INDEX IF NOT EXISTS idx_magma_subs_account
    ON magma_subscriptions (subscriber_id, status, created_at);

-- ------------------------------------------------------------------- debits ----
CREATE TABLE IF NOT EXISTS magma_usage_debits (
    id              UUID PRIMARY KEY,
    business_id     UUID NOT NULL,
    subscriber_id   UUID NOT NULL,
    subscription_id UUID NOT NULL REFERENCES magma_subscriptions(id) ON DELETE CASCADE,
    session_id      UUID,
    bytes           BIGINT NOT NULL DEFAULT 0,
    seconds         BIGINT NOT NULL DEFAULT 0,
    source          VARCHAR(16) NOT NULL DEFAULT 'RADIUS',
    created_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    updated_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    CONSTRAINT magma_usage_debits_source_chk CHECK (source IN ('RADIUS','ADJUSTMENT','MIGRATION')),
    CONSTRAINT magma_usage_debits_session_uniq UNIQUE (session_id, subscription_id)
);

CREATE INDEX IF NOT EXISTS idx_magma_debits_subscriber
    ON magma_usage_debits (subscriber_id, created_at DESC);
CREATE INDEX IF NOT EXISTS idx_magma_debits_subscription
    ON magma_usage_debits (subscription_id);

COMMIT;
