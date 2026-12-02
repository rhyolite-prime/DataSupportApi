-- MagmaNet — subscriber PIN: a second, shorter self-service credential.
--
-- The password (migration 0005) is the strong, hotspot-projectable credential:
-- bcrypt hash in magma_subscribers.password_hash, mirrored into
-- radius.radcheck as Crypt-Password so the RouterOS login page and the portal's
-- server-side login share it.
--
-- The PIN is the quick credential for the captive portal's account flows, e.g.
-- signing in to buy again without re-typing a password. Deliberately NOT
-- projected into RADIUS: 4-8 digits is too weak to be a hotspot
-- authentication secret.
--
-- Brute-force budget: PIN login shares failed_logins / locked_until with the
-- password login, so guessing at either credential trips the same lockout.
--
-- Safe to run on a live database: every change is additive.

BEGIN;

ALTER TABLE magma_subscribers
    ADD COLUMN IF NOT EXISTS pin_hash   TEXT,
    ADD COLUMN IF NOT EXISTS pin_set_at TIMESTAMPTZ;

COMMIT;
