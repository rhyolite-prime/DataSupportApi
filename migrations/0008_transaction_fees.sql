-- MagmaNet — persist payment provider fees and net revenue.
-- Existing rows receive zero fees; new checkout rows are calculated from the
-- tenant's HubtelPaymentApi.FeesInPercentage configuration.

BEGIN;

ALTER TABLE magma_transactions
    ADD COLUMN IF NOT EXISTS transaction_fee NUMERIC(12,2) NOT NULL DEFAULT 0;

COMMIT;
