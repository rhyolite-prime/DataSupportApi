# MagmaNet — partner payment callbacks

An integrating ISP can ask MagmaNet to be told the outcome of a payment. Pass a
`callbackUrl` on the USSD checkout request; once the mobile-money payment has
been verified with the provider **and** every MagmaNet record is settled
(subscription active, transaction `SUCCESS`, intent `PROVISIONED`), MagmaNet
posts a small result payload to that URL.

**No `callbackUrl` → no callback.** The feature is entirely opt-in per checkout.

## 1. Request

`POST /api/v1/magma/portal/ussd/checkout` (credential-scoped: `ClientId` /
`ClientSecret` headers identify the business).

```json
{
  "zoneId": "*{{zoneId}}*",
  "planId": "35dac097-12b6-401b-64d6-f648d82cf16d",
  "msisdn": "233503789505",
  "provider": "telecel",
  "beneficiaryMsisdn": "",
  "callbackUrl": "https://api.getflashx.com/ussd/payment-callback"
}
```

`callbackUrl` is optional and is validated when the checkout is created:

| Rule | Reason |
| --- | --- |
| `http://` or `https://` only | no other scheme will be dialled |
| a host is required | `https://` alone is refused |
| no embedded credentials (`user:pass@`) | they would leak into logs |
| no spaces or control characters | header/line injection |
| a numeric port only, if any | anything else is not a port |
| must resolve to a public host | loopback, `10/8`, `172.16/12`, `192.168/16`, `169.254/16`, `100.64/10` and `localhost` are refused (SSRF) |
| at most 2048 characters | keeps the intent row, and logs, sane |

A rejected URL fails the checkout with `400` and a message naming the problem, so
the calling system can correct it instead of discovering it at payment time.

## 2. The callback

`POST` to your exact `callbackUrl`, `Content-Type: application/json`:

```json
{
  "Amount": 0.2,
  "DataPlan": "DAY-1",
  "CustomerPhoneNo": "0503789505",
  "BeneficiaryPhoneNumber": "0244256444",
  "TransactionReference": "MG-7dd6d20d7877",
  "PaymentReference": "c4f2bc3751c9429aa19a4c35a8bc1bb0",
  "ZoneCode": "ACC-01",
  "Status": "SUCCESS",
  "PaidAt": "2026-12-06T14:36:04Z"
}
```

| Field | Meaning |
| --- | --- |
| `Amount` | Amount collected, as a JSON **number** (`0.2`, never `"0.2"`). |
| `DataPlan` | The plan's `plan_code` — the identifier your catalogue uses. |
| `CustomerPhoneNo` | The **payer's** number, local form (`0503789505`): the number whose wallet was charged. |
| `BeneficiaryPhoneNumber` | Present **only** when the plan was bought for someone else. Absent on a self-purchase. |
| `TransactionReference` | MagmaNet reference for the payment. **Use this as the idempotency key.** |
| `PaymentReference` | The provider's transaction id (may be absent). |
| `ZoneCode` | The zone the plan belongs to. |
| `Status` | `SUCCESS` (a callback is only sent for settled payments). |
| `PaidAt` | Settlement time, UTC, RFC 3339. |

Requests also carry these headers:

- `X-Magma-Event: payment.callback`
- `X-Magma-Transaction-Reference: <TransactionReference>`

### What you must do

- Reply `2xx` to acknowledge. Any other status, or no response, is treated as a
  failure and retried.
- **De-duplicate on `TransactionReference`.** A callback can legitimately arrive
  more than once (a retry after your endpoint timed out, or a resend requested by
  an operator).
- Treat the callback as notification, not as the source of truth for activation —
  the customer's plan is already active by the time it is sent.

### Retries

Delivery is queued durably and attempted immediately after the payment settles.
Failures are retried with exponential backoff (1, 2, 4 … up to 60 minutes),
**8 attempts in total**, after which the callback is left `DEAD` and visible to
operators. Make your endpoint fast: the request times out after 15 seconds.

## 3. Checking a delivery

Operators can see, per checkout intent:

| Column | Meaning |
| --- | --- |
| `callback_url` | The partner endpoint recorded on the intent. |
| `partner_callback_status` | `PENDING`, `DONE`, `FAILED` or `DEAD`. |
| `partner_callback_attempts` | Attempts made so far. |
| `partner_callback_last_error` | Last failure (`HTTP 500`, `no response`, …). |
| `partner_callback_at` | When delivery succeeded. |

To resend (for example after fixing an outage):

```
POST /api/v1/magma/admin/checkout-intents/{intentId}/partner-callback
{ "callbackUrl": "https://api.getflashx.com/ussd/payment-callback" }   # optional override
```

`callbackUrl` in the body is optional — omit it to reuse the URL already stored on
the intent. The endpoint refuses (`400`) when the payment has not settled, so a
partner is never told about money that has not arrived.

## 4. Operational notes

- The callback is delivered from the outbox worker; the ten-minute job drains the
  same queue as a safety net, so a crashed process cannot strand a callback.
- Nothing about the buyer's payment depends on the callback succeeding: a partner
  outage delays the notification, it does not fail or reverse the payment.
- `Amount` is written with 15 significant digits by the JSON writer. This is
  deliberate: the default 17-digit renderer would emit `0.20000000000000001`.
