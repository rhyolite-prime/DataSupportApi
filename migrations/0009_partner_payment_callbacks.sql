-- MagmaNet — partner payment callbacks.
--
-- An integrating ISP can hand the USSD checkout request its own `callbackUrl`.
-- Once the payment provider's callback has been verified and every MagmaNet
-- record is settled, the partner is sent a small result payload (amount, data
-- plan, customer number, beneficiary number). The URL is persisted on the
-- checkout intent, which is the row completeCheckout() claims, so the callback
-- is fired exactly once per successful payment and only when the partner asked
-- for one — an intent with no callback_url never produces a partner callback.
--
-- The outbox pair records the delivery attempt: magma_outbox carries the
-- durable, retried job (event_type PARTNER_PAYMENT_CALLBACK), while
-- partner_callback_status/-attempts/-last_error on the intent give operators a
-- readable answer to "did the partner get told?" without joining the outbox.
--
-- Safe to run on a live database: additive, nullable, no backfill needed.

BEGIN;

ALTER TABLE magma_checkout_intents
    ADD COLUMN IF NOT EXISTS callback_url TEXT;

ALTER TABLE magma_checkout_intents
    ADD COLUMN IF NOT EXISTS partner_callback_status VARCHAR(16);

ALTER TABLE magma_checkout_intents
    ADD COLUMN IF NOT EXISTS partner_callback_attempts SMALLINT NOT NULL DEFAULT 0;

ALTER TABLE magma_checkout_intents
    ADD COLUMN IF NOT EXISTS partner_callback_last_error TEXT;

ALTER TABLE magma_checkout_intents
    ADD COLUMN IF NOT EXISTS partner_callback_at TIMESTAMPTZ;

DO $$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM pg_constraint
                   WHERE conname = 'magma_intent_partner_callback_status_chk'
                     AND conrelid = 'magma_checkout_intents'::regclass) THEN
        ALTER TABLE magma_checkout_intents
            ADD CONSTRAINT magma_intent_partner_callback_status_chk
            CHECK (partner_callback_status IS NULL
                   OR partner_callback_status IN ('PENDING','DONE','FAILED','DEAD'));
    END IF;
END $$;

CREATE INDEX IF NOT EXISTS idx_magma_intents_partner_callback
    ON magma_checkout_intents (partner_callback_status)
    WHERE partner_callback_status IS NOT NULL;

COMMIT;
