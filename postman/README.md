# MagmaNet Postman collection

`MagmaNet.postman_collection.json` covers the 126 documented request examples (the route table declares 159 `ADD_METHOD_TO` mappings across admin, portal, operations, webhooks and internal) with example
bodies, query parameters and descriptions. `MagmaNet.local.postman_environment.json` holds the
local defaults.

## Import

Postman → **Import** → drop both files → select the **MagmaNet - local** environment.

## Variables

| Variable | Purpose |
| --- | --- |
| `baseUrl` | API base, default `http://localhost:5702` |
| `clientId` / `clientSecret` | Business API key (bcrypt-hashed in `business_api_keys`) |
| `internalSecret` | Value of `custom_config.magma_net.internalSecret`, used by `/internal/jobs/*` |
| `businessId` | Tenant UUID, for reference (the server derives it from the API key) |
| `zoneCode` | Zone used by the portal bootstrap and webhooks |
| `zoneId`, `planId`, `subscriberId`, `subscriptionId`, `transactionId`, `intentId`, `batchId`, `agentId`, `alertId`, `ticketId`, `workOrderId`, `deviceId`, `staffId` | Captured automatically by the create requests |
| `mac`, `voucherCode`, `deviceToken` | Values you fill in when testing a hotspot client |

## Authentication

* `/admin/*` and `/internal/*` requests send `ClientId` + `ClientSecret`. They resolve to a
  `business_id`, which scopes every query — there is no tenant parameter anywhere in the paths.
  Create a key with the existing business API-key service (bcrypt); do not insert a plaintext
  secret into `business_api_keys`.
* `/internal/jobs/*` instead send `X-Magma-Internal-Secret` and also accept `GET`, because some
  schedulers can only issue GET requests.
* `/portal/*` requests send `ClientId` + `ClientSecret` as well; the tenant (`business_id`) is
  resolved from those credentials — there is no tenant parameter anywhere in the paths, and any
  `?business=` / body `business` fields are ignored. The exception is that `POST /portal/checkout/auth`
  and `GET /portal/account` additionally need a subscriber Bearer token (the PIN-issued JWT, or the
  legacy HMAC token for account); the token's business must match the calling business. Public
  captive-portal callers must present the credential pair of the business whose plans they serve —
  deploy the page behind your own server-side injection or proxy so the pair is not exposed to
  arbitrary hotspot clients.
* `/webhooks/*` are called by the payment providers and cannot carry caller credentials. They are
  verified by querying the provider before anything is provisioned, so the unauthenticated path is
  safe.

Every response has the shape `{ "success": bool, "message": string, "result": object|array,
"error": object, "targetUrl": string }`.

## Sandbox walkthrough

With `custom_config.magma_net.sandboxPayments: true` in `config.json` (the default) no provider
is contacted, so the full purchase flow works locally. Change it to `false` for live provider calls,
then restart the API:

1. **Portal → Bootstrap** — confirm the zone resolves and plans are returned (note the `zone.id` and each plan's `id`).
2. **Portal → Create checkout — guest** (or **Create checkout — signed-in subscriber** after the PIN login) —
   captures `intentId`; status comes back `PROVISIONED`.
3. **Portal → Checkout status** — verify `result.ready_to_login`.
4. **Portal → Hotspot login** — returns 409 until the MAC is visible in the router's host table,
   which is expected on a laptop that is not actually on the hotspot.
5. **Redeem a voucher** instead by setting `voucherCode` from a batch created in
   **Operations → vouchers**.

## Notes

* Routes were checked against the `ADD_METHOD_TO` table in `controllers/Magma*Controller.h`, so
  every request in the collection maps to a real handler.
* `Operations` and `Admin` share the `/api/v1/magma/admin/*` prefix; the folders only group by
  intent.
* The first time you run **Register Quartz schedules**, the ten-minute/hourly/daily jobs start
  firing at the API's own base URL — make sure that host is reachable from the scheduler.
