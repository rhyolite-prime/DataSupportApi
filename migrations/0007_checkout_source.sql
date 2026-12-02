-- MagmaNet — checkout source tracking.
--
-- A checkout intent can originate from the subscriber web portal (WEB, the
-- default for existing rows) or from the subscriber USSD service (USSD), so
-- the fulfilment path, the receipt copy and any per-channel reporting can
-- tell the two apart. Server-set only; never read from the request JSON.
--
-- USSD purchases may carry no device MAC (the buyer is on a phone session,
-- not a hotspot device), so mac_address is relaxed to nullable. The portal
-- still requires one for WEB checkouts (validated in the service layer).
--
-- Safe to run on a live database: every change is additive.

BEGIN;

ALTER TABLE magma_checkout_intents
    ADD COLUMN IF NOT EXISTS source VARCHAR(8) NOT NULL DEFAULT 'WEB';

ALTER TABLE magma_checkout_intents
    ALTER COLUMN mac_address DROP NOT NULL;

DO $$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM pg_constraint
                   WHERE conname = 'magma_intent_source_chk'
                     AND conrelid = 'magma_checkout_intents'::regclass) THEN
        ALTER TABLE magma_checkout_intents
            ADD CONSTRAINT magma_intent_source_chk CHECK (source IN ('WEB','USSD'));
    END IF;
END $$;

COMMIT;
