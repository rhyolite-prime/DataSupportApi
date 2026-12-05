# MagmaNet deployment runbook

> Planning context — phases, test gates, KPIs, maintenance cadence and the
> go-live checklist — lives in [`MagmaNet_Roadmap.md`](../../MagmaNet_Roadmap.md).

MagmaNet is the community-WiFi control plane implemented inside DataSupportApi:
captive-portal checkout (MTN/Telecel MoMo, card), vouchers and agents, RADIUS
projection, MikroTik provisioning, monitoring, invoicing and reporting.

The **control plane is never in the data path**. If the API or FreeRADIUS is
unreachable, existing hotspot sessions keep working (RouterOS caches the last
`Access-Accept`); new purchases simply wait until the tunnel recovers.

```
               MTN / Telecel fibre (CGNAT is fine)
 hotspot clients ──► mANTBox ax 15s (bridge) ──► gateway (RB5009/CCR2004/hEX S)
                                                      │  WireGuard, outbound only
                                                      ▼
                                         VPS 10.200.0.1: FreeRADIUS + PostgreSQL
                                              + DataSupportApi (:5702)
```

## 1. Database

```bash
psql "$DATABASE_URL" -f migrations/0001_magma_schema.sql
psql "$DATABASE_URL" -f migrations/0002_radius_schema.sql
psql "$DATABASE_URL" -f migrations/0003_magma_seed.sql
# optional — only once session volume justifies it (rewrites magma_sessions):
psql "$DATABASE_URL" -f migrations/0004_partitioning.sql
psql "$DATABASE_URL" -f migrations/0005_subscriber_accounts.sql
psql "$DATABASE_URL" -f migrations/0006_subscriber_pin.sql
psql "$DATABASE_URL" -f migrations/0007_checkout_source.sql
psql "$DATABASE_URL" -f migrations/0008_transaction_fees.sql
```

`0007` tracks where a checkout came from (`magma_checkout_intents.source`: `WEB`
or `USSD`) and relaxes `mac_address` to nullable (USSD buyers have no hotspot
device yet). Existing rows default to `WEB`. `0008` adds `magma_transactions.transaction_fee`.
For new bundle checkouts, the service reads `HubtelPaymentApi.FeesInPercentage` from
the tenant's `business_accounts.configuration_data`, calculates the fee on the charged
gross amount (for example `2` means 2%), and stores `net_amount` as tax-exclusive revenue
minus that fee. If the setting is missing it defaults to zero; invalid values are rejected.
Existing transactions retain a zero fee.

### Checkout channels and buying for someone else

Web checkout (`POST /portal/checkout/guest`, `POST /portal/checkout/auth`)
initiates a **Hubtel hosted checkout**; the response carries `checkoutUrl`,
which the frontend redirects the buyer to (MoMo and card are both handled by
the hosted page). `POST /portal/checkout/ussd` is the machine-facing flavour
for the USSD platform: same credentials, pushes the MoMo prompt to the payer's
phone via Hubtel direct receive money and returns the prompt `message`
(e.g. "Authorize Payment by entering PIN on your mobile device…") at the top
level of the envelope for the menu to read out. The USSD payload is
`{zoneId, planId, msisdn, provider, beneficiaryMsisdn}` — `zoneId` may be
empty (the buyer dialed a shared shortcode; the tenant's oldest LIVE zone is
billed), and `provider` is the network the code was dialed on (`mtn` /
`vodafone` / `telecel` / `airtel`), mapped to Hubtel's MoMo channel; anything
else is rejected. Sandbox mode (`custom_config.magma_net.sandboxPayments: true`
in `config.json`) skips Hubtel entirely and provisions immediately for both.

All checkout channels accept `beneficiaryMsisdn`/`beneficiaryName`: the plan is
credited to the beneficiary's account — topped up if it exists, opened if
not — while the buyer pays. The buyer's device is not bound to the
beneficiary's account. An account with no password and no PIN (a fresh
beneficiary, or a first-time USSD buyer) cannot log in yet, so after payment
the server sets a 6-digit default PIN and SMSes it with access instructions
(`pin_hash`/`pin_set_at` on `magma_subscribers`).

`0004` is optional and nothing in the C++ depends on it. `magma_sessions` gets one
row per RADIUS session (not one per interim update), so a plain table is fine for the
first few thousand subscribers. Without `0004`, prune from cron instead of dropping
partitions:

```bash
psql "$DATABASE_URL" -c "DELETE FROM magma_sessions WHERE started_at < now() - interval '13 months';"
```

**ORM note:** the MagmaNet tables are accessed with hand-written SQL
(`execSqlCoro` + `utils/DbUtils.h`), not Drogon models. Running
`drogon_ctl create model` against this database will generate ~23 `Magma*` model
files that nothing uses — and a partitioned `magma_sessions` has no single-column
primary key, so its generated model would be unusable. If they appear, delete
`models/Magma*.h` and `models/Magma*.cc`; `CMakeLists.txt` only globs that
directory, so they disappear from the build automatically.

Provision a tenant and its default catalogue:

```sql
SELECT * FROM magma_provision_tenant('<business uuid>', 'KANESHIE', 'Kaneshie Market', 'Okaikoi South');
```

### Demo data (staging only)

`seeds/magma_demo_data.sql` fills every MagmaNet table so the admin, portal and
reporting screens have something to show: 3 zones, 6 devices, 12 subscribers with
subscriptions and usage, 39 accounting sessions, 30 payments, 4 invoices, 70
vouchers, 3 agents with wallets, 5 staff, tickets, work orders, alerts, audit rows,
outbox events and zone costs.

```bash
psql "$DATABASE_URL" \
     -v business_id="<business uuid>" \
     -v secrets_key='<copy custom_config.magma_net.secretsKey>' \
     -v hmac_key='<copy custom_config.magma_net.hmacKey>' \
     -v pepper='<copy custom_config.magma_net.voucherPepper>' \
     -f seeds/magma_demo_data.sql
```

Pass the same keys configured in `config.json → custom_config.magma_net`,
otherwise seeded voucher codes and device secrets cannot be read by the API.
The psql variables are optional; if omitted, the seed script falls back to its
demo defaults. To use those defaults, temporarily set the matching demo values
in your local `custom_config.magma_net` block before starting the API.

`"$DATABASE_URL"` is any libpq connection string, e.g.
`postgresql://postgres:secret@localhost:5432/datasupport`; if you don't have that
variable, use the equivalent flags:
`psql -h localhost -U postgres -d datasupport -f seeds/magma_demo_data.sql`.
Find the tenant id with `SELECT id, business_name FROM business_accounts;` and pass it
as `-v business_id=...` when the database has more than one tenant. The script needs `pgcrypto` (contrib), is
idempotent, and never deletes anything. It prints the fixed test credentials:

| What | Value |
| --- | --- |
| Agent login | `0244555666` / PIN `1234` |
| Staff login | `0244000001` / PIN `2468` (ADMIN) |
| Voucher | `TEST-<tag>-001` where `<tag>` is printed by the script (plan DAY-1) |
| Hotspot login | `mg:<subscription uuid>` / `demo-radius-1` |
| RADIUS client | gateways `10.200.1.10`, `10.200.1.20`, `10.200.1.30` |

## 2. Secrets and configuration

All MagmaNet runtime settings are read from `config.json → custom_config.magma_net`;
there are no MagmaNet OS environment-variable overrides. Edit that block and
restart the API to apply changes. Use deployment-specific, stable secret values
and protect the config file (do not commit production secrets).

| Config key | Purpose |
| --- | --- |
| `secretsKey` | AES-256 key for encrypted columns (RADIUS secrets, API passwords, Ghana Card, voucher codes); use at least 32 characters |
| `hmacKey` | voucher-code hashes + portal/agent/staff tokens |
| `voucherPepper` | additional pepper mixed into voucher hashes |
| `internalSecret` | `X-Magma-Internal-Secret` for job + device endpoints |
| `sandboxPayments` | `true` skips Hubtel/Paystack and activates plans immediately; `false` uses live providers |
| `radius.secret` | Default RADIUS shared secret |
| Other keys | URLs, ports, taxes, TTLs, job intervals, currency and RouterOS defaults (see the complete example in `config.json`) |

Losing `secretsKey` makes existing encrypted values unreadable — back it up
securely with the database. Empty or missing encryption/HMAC keys cause ephemeral
keys to be generated, which are not suitable for production.

Per-tenant payment credentials live in `business_accounts.configuration_data`:

```json
{
  "HubtelPaymentApi": {"ApiIdOrUsername": "...", "ApiKeyOrPassword": "...", "PosSalesAccountId": "...", "FeesInPercentage": 2},
  "HubtelSmsApi":     {"ApiIdOrUsername": "...", "ApiKeyOrPassword": "...", "SenderId": "MagmaNet"},
  "RhyoliteSmsApi":   {"BaseUrl": "https://sms-api.rhyoliteprime.com", "ApiKey": "...", "DeviceId": "...", "SimSlot": 2, "Ttl": 3600},
  "PaystackApi":      {"ApiKey": "sk_live_..."}
}
```

## 3. FreeRADIUS

* `freeradius/mods-available-sql.conf` → `/etc/freeradius/3.0/mods-available/sql`
* `freeradius/clients.conf.snippet` → append to `clients.conf`
* `freeradius/default-site-snippet.conf` → merge into `sites-available/default`

```bash
ln -s ../mods-available/sql /etc/freeradius/3.0/mods-enabled/sql
systemctl restart freeradius
freeradius -X    # confirm rlm_sql_postgresql loads and reads radius.nas
```

Gateways are inserted into `radius.nas` by `MagmaDeviceService` when a device is
registered with `role = GATEWAY`; no manual client entry is needed.

### FreeRADIUS on a Raspberry Pi instead of the VPS

For a single-site test the RADIUS server can sit next to the access point. Keep
the **API and PostgreSQL in the cloud** (payment webhooks and the portal need a
public HTTPS origin) and run only the daemon on the Pi — do not move the database
to the SD card.

| Host | WireGuard | LAN |
| --- | --- | --- |
| VPS (API + PostgreSQL + wg0) | `10.200.1.1` | public |
| Raspberry Pi (FreeRADIUS) | `10.200.1.2` | `192.168.88.2` |
| mANTBox ax 15s (hotspot/NAS) | `10.200.1.10` | `192.168.88.1` |

All peers are `/32` in the same `10.200.1.0/24` subnet (`wg0-server.conf` ships
`10.200.0.1/24` — change it to `10.200.1.1/24`), with `PersistentKeepalive = 25`
on both site peers.

**On the Pi**, in `mods-available/sql` set `server = "10.200.1.1"` (the rest of
the shipped file is unchanged), give FreeRADIUS its own role with
`SELECT/INSERT/UPDATE/DELETE` on `radius` and `USAGE` on `radius` sequences only —
it has no business reading `magma_*` — and allow it in `pg_hba.conf` as
`10.200.1.2/32 scram-sha-256`. Then:

```bash
radtest mg:<subscription uuid> <radius secret> 127.0.0.1 0 <shared secret>
```

**On the gateway**, point RADIUS at the Pi over the LAN (low latency) and pin the
source address so accounting carries the tunnel IP the API uses for CoA:

```
/radius add address=192.168.88.2 src-address=10.200.1.10 secret="<device secret>" \
    service=hotspot,login authentication-port=1812 accounting-port=1813
/radius incoming set accept=yes port=3799
```

RouterOS only processes CoA/disconnect from an address configured in `/radius`,
and the API sends them from the VPS, so add one more entry — same secret, source
address `10.200.1.1`, `service=login` (inert unless `/user aaa` uses RADIUS):

```
/radius add address=10.200.1.1 secret="<same device secret>" service=login
```


### Subscriber accounts (MSISDN + password + PIN)

`migrations/0005_subscriber_accounts.sql` turns a subscriber into an **account**;
`migrations/0006_subscriber_pin.sql` adds the PIN; `migrations/0007_checkout_source.sql` adds checkout `source` and relaxes `mac_address`; `migrations/0008_transaction_fees.sql` adds the fee column.
Vouchers and cash sales still work; they now credit the account instead of
minting a throw-away network identity.

| Question | Answer |
| --- | --- |
| What is the username? | The MSISDN, normalised to `0XXXXXXXXX` (what `PhoneNumberFormatter` produces) |
| What is the password? | Whatever the customer chose in the portal, stored as bcrypt and sent to RADIUS as `Crypt-Password` |
| How do they set it? | `POST /portal/auth/password/request` → SMS code, then `POST /portal/auth/password` with the code |
| What is the PIN? | A 4-8 digit quick credential for the portal (`POST /portal/auth/pin/login`). Never projected into RADIUS. |
| How do they set the PIN? | `POST /portal/auth/pin/request` → SMS code, then `POST /portal/auth/pin` with the code |
| What does PIN login return? | An HS256 JWT (`JwtBearer` config). It unlocks `POST /portal/checkout/auth` and `GET /portal/account`. |
| Can they buy without an account? | Yes: `POST /portal/checkout/guest` with just a phone number; the subscriber is registered on the spot and completes their profile later |
| How many devices? | `Simultaneous-Use := <plan.device_limit>` (1–3); every session debits the same pool |
| What if they buy twice? | The second bundle **queues** behind the running one; consumption is FIFO |
| Unlimited over a volume bundle? | The unlimited package wins — volume bundles pause untouched and resume at expiry |
| Where do the bytes go? | `magma_usage_debits`, one row per (session, bundle), so a dispute is answerable |

**Buying a plan in the captive portal** takes `zoneId` and `planId` (from the
`bootstrap` payload, which now includes both) — never the display codes. The
backend resolves the `zoneCode`/`planCode` and enforces that the plan is on
sale in that zone before starting the payment. Signed-in subscribers call
`POST /portal/checkout/auth` with the PIN-login JWT; visitors call
`POST /portal/checkout/guest` with a phone number and are registered as a
(brand-new, WALK_IN) subscriber automatically.

**FreeRADIUS must be able to check the hash.** `Crypt-Password` is verified with
crypt(3), and the browser must be able to send the password, so the hotspot has
to use **PAP**:

```rsc
/ip hotspot profile set [find name=magma-hotspot] login-by=http-pap
```

Without that the gateway sends CHAP and a bcrypt hash cannot be checked — logins
fail with "invalid username or password" while `radtest` succeeds. PPPoE already
uses PAP (`/ppp aaa set use-radius=yes`), so the same credential works there.

**The RADIUS shape for an account** (what `MagmaRadiusService::projectAccount`
writes, idempotently):

```text
radcheck  <msisdn>  Crypt-Password     :=  $2b$08$…
radcheck  <msisdn>  Simultaneous-Use   :=  2
radreply  <msisdn>  Mikrotik-Rate-Limit       =  2000k/5000k
radreply  <msisdn>  Session-Timeout           =  2592000
radreply  <msisdn>  Idle-Timeout              =  1800
radreply  <msisdn>  Acct-Interim-Interval     =  60
radreply  <msisdn>  Mikrotik-Total-Limit      =  2147483648   -- only for volume bundles
radreply  <msisdn>  Mikrotik-Total-Limit-Gigawords = 0
```

`Session-Timeout` is capped at 24 h per login (the bundle's own clock is what
ends it); `Mikrotik-Total-Limit` carries the **shared** pool and is omitted while
an unlimited package is running, so volume bundles cannot cap an unlimited
session.

Each (subscribing) account additionally keeps one device credential — the
one the portal uses to log a device in immediately after a purchase, before a
password exists. It follows the bundle in force and is deleted when that bundle
ends; `loginClient` reads it from the bundle in force, not merely the newest row.
The username prefix tells you where the purchase came from: `mg:<uuid>` for
guest purchases, `acct:<uuid>` for purchases made by a registered account.

**Bundle switches do not disconnect anyone.** `refreshAccount` re-projects the
credential and sends a CoA **rate/limit change** to the live sessions
(`/radius incoming set accept=yes port=3799`). Only a customer with nothing left
(no bundle in force) is disconnected.

**Telemetry to watch**

```sql
SELECT status, count(*) FROM magma_subscriptions GROUP BY 1;
SELECT count(*) FROM magma_subscriptions WHERE status='QUEUED';
SELECT count(*), sum(bytes) FROM magma_usage_debits WHERE created_at > now() - interval '1 day';
SELECT username, attribute, value FROM radius.radcheck
WHERE username NOT LIKE 'mg:%' AND username NOT LIKE 'acct:%' AND username NOT LIKE 'mgp:%';
```

The ten-minute job (`syncUsage` → `enforceLimits`) writes debits, refreshes
`remaining_mb`, depletes exhausted bundles, promotes the next `QUEUED` bundle and
re-projects it. `enforceLimits` also self-heals: an account with a queued bundle
and nothing in force is promoted even if an earlier promotion failed.

**Runbook**

| Task | How |
| --- | --- |
| Customer forgot the password | They use `auth/password/request` themselves; support must not set passwords by hand |
| Support goodwill bundle | `POST /admin/subscribers/{id}/bundles` with `{"planId":…, "note":…}` — activates now or queues |
| Portal says the gateway rejects the login | Run `radtest <msisdn> <password> 127.0.0.1 0 testing123`; if that passes, check `login-by=http-pap` and that `radius.nas` has the gateway |
| Rate looks stale after a manual DB fix | `POST /admin/subscribers/{id}/credential/refresh` (CoA, no disconnect) |
| Verify the hash | `SELECT crypt('their-password', password_hash) = password_hash FROM magma_subscribers WHERE msisdn='0244123456';` |

**Demo credentials** seeded for the first four subscribers (staging only):
`0244123456`, `0201234567`, `0551234567`, `0271234567` — password `Magma@2026`.
The seed also gives Ama a paying-ahead bundle (`QUEUED`, MONTH-1) and one
`magma_usage_debits` row so the portal account page is not empty.

## 4. Gateways and APs

1. Import `wireguard/gateway-wg.rsc` on the gateway (unique `10.200.1.x`).
2. Import `mikrotik/gateway-bootstrap.rsc` (hotspot, RADIUS client, CoA, firewall).
3. Bridge each sector AP per `mikrotik/ap-bridge.rsc`.
4. Register the gateway through the API and push config:

```bash
curl -X POST "$API/api/v1/magma/admin/devices" \
  -H "ClientId: $CLIENT_ID" -H "ClientSecret: $CLIENT_SECRET" \
  -H 'Content-Type: application/json' \
  -d '{"name":"Kaneshie GW","role":"GATEWAY","zoneId":"<zone uuid>",
       "serialNumber":"HG60ABCD1234","tunnelIp":"10.200.1.10",
       "restPort":80,"apiUsername":"magma-api","apiPassword":"..."}'
# response contains radiusSecret once — paste it into the gateway
curl -X POST "$API/api/v1/magma/admin/devices/<device id>/config" \
  -H "ClientId: $CLIENT_ID" -H "ClientSecret: $CLIENT_SECRET"
```

**PoE warning:** mANTBox ax 15s takes **passive 18–28 V** PoE. A standard
802.3af/at injector (48 V) destroys the unit. mANT 15s is a passive antenna and
needs a separate radio (BaseBox/NetBox/NetMetal).

### mANTBox ax 15s as the gateway (no separate router)

The mANTBox ax 15s (L22UGS-5HaxD2HaxD-15S) is a complete RouterOS device — dual-core
IPQ-5010 at 800 MHz, 256 MB RAM, licence **level 4**, one GbE port with 18–28 V
passive PoE-in, one 2.5G SFP cage — so it can be the zone gateway itself. Three
numbers decide the design:

| Limit | Value | Consequence |
| --- | --- | --- |
| Licence | **L4 = 200 concurrent hotspot users** | 400 registered users at 25 % concurrency is 100 — fits, but the ceiling is real. An L5 key (software ID from `/system license print`) raises it to 500. |
| CPU with per-user queues | ~100–250 Mbps of mixed traffic | Keep the fibre plan ≤100 Mbps per gateway, or shape with fewer queues |
| Radio | ~60–80 associated clients per band | 400 users need 3–5 sectors, not one |

There is **no PoE-out**, so each AP is powered by its own 24 V injector (included) or
a 24 V passive switch. Never 802.3af/at 48 V.

**Scale-out layout for 400 users — one zone per sector AP:**

```
            Telecel ONT ── SFP (2.5G)
   mANTBox #0  WAN router + management only (hotspot disabled)
        │ ether1 (VLAN trunk)
    switch ──── mANTBox #1  hotspot + NAT, zone KANESHIE-N   wg 10.200.1.11
        ├────── mANTBox #2  hotspot + NAT, zone KANESHIE-S   wg 10.200.1.12
        └────── mANTBox #3  hotspot + NAT, zone KANESHIE-E   wg 10.200.1.13
                              │  RADIUS
                        Raspberry Pi (FreeRADIUS)
```

Each sector AP is registered as its **own device** with `role = GATEWAY`, its own
`tunnelIp`, its own zone and therefore its own `radius.nas` secret. MagmaNet keys
CoA on `host(radacct.nasipaddress) = host(magma_devices.tunnel_ip)`, so multiple
NASes work without code changes; `loginDevice` resolves the gateway per zone.

Customers who move between sectors re-authenticate against the new hotspot
(different NAT domain). MAC-cookie (`login-by=http-chap,mac-cookie`) makes that
invisible to them.

**Single Ethernet port, WAN and LAN on one cable.** With the ONT on copper you need
VLAN separation on `ether1`:

```rsc
/interface bridge add name=br-wan
/interface bridge add name=br-lan vlan-filtering=yes
/interface vlan add name=vlan-wan interface=br-lan vlan-id=100
/ip dhcp-client add interface=vlan-wan disabled=no
/interface bridge port add bridge=br-lan interface=ether1 pvid=10
/interface bridge vlan add bridge=br-lan vlan-ids=100 tagged=ether1
```

Put the ONT on an access port of VLAN 100 in the switch; everything else stays on
VLAN 10. If the ONT offers fibre, plug it straight into the SFP cage and keep
`ether1` as a plain LAN trunk.

## 5. Scheduled jobs

Register the Quartz callbacks once after deployment:

```bash
curl -X POST "$API/api/v1/magma/internal/jobs/register-schedules" \
  -H "X-Magma-Internal-Secret: <custom_config.magma_net.internalSecret>"
```

| Callback | Suggested schedule | Work |
| --- | --- | --- |
| `jobs/ten-minute` | every 10 min | accounting sync, expiry/depletion, fair-use throttle, outbox drain |
| `jobs/hourly` | hourly | device health sweep, pending-payment reconciliation |
| `jobs/daily` | 02:30 | invoice run, overdue suspension |

If no scheduler is available, put the same calls in cron:

```cron
*/10 * * * * curl -fsS -X POST -H "X-Magma-Internal-Secret: $S" https://api.magmanet.gh/api/v1/magma/internal/jobs/ten-minute
0 * * * *    curl -fsS -X POST -H "X-Magma-Internal-Secret: $S" https://api.magmanet.gh/api/v1/magma/internal/jobs/hourly
30 2 * * *   curl -fsS -X POST -H "X-Magma-Internal-Secret: $S" https://api.magmanet.gh/api/v1/magma/internal/jobs/daily
```

## 6. Captive portal

`portal/index.html` is a dependency-free captive-portal SPA (plan selection, MoMo
prompt, polling, voucher redemption, agent login). Serve it from the API's
`document_root` (`./portal/`), the VPS reverse proxy, or a CDN. It calls the
`/api/v1/magma/portal/*` endpoints with relative URLs, so it works on the same
origin as the API and needs no CORS setup.

**The portal endpoints require the business `ClientId`/`ClientSecret`.** Do not commit
those into `portal/index.html` — anyone who can reach the page would hold keys that unlock
the whole control plane (admin endpoints accept the same pair). Serve the page behind a
server-side injection step or a same-origin proxy that attaches the credential pair
(e.g. a placeholder that your web server substitutes at deploy time, or a thin proxy
forwarding to the API), and issue a dedicated credential pair for the portal so it can be
rotated independently.

Point the hotspot `login.html` at `/portal/index.html?zone=KANESHIE&mac=$(mac)&ip=$(ip)`;
RouterOS substitutes `$(mac)`/`$(ip)` for the client.

## 7. Endpoint map

Captive portal (business `ClientId`/`ClientSecret` required on **every** row — the tenant
is resolved from those credentials and `?business=` / body `business` fields are ignored):

| Method | Path | Purpose |
| --- | --- | --- |
| GET | `/api/v1/magma/portal/bootstrap?zone=CODE` | branding, zone status, zone id, plans |
| GET | `/api/v1/magma/portal/plans?zone=CODE&planType=VOLUME` | **active** plans as `{id, name, planCode, planType, price}`; `planType` optional, one of `TIME`/`VOLUME`/`UNLIMITED` or comma separated |
| POST | `/api/v1/magma/portal/checkout/guest` | start MoMo/card checkout; registers the subscriber from `msisdn` |
| POST | `/api/v1/magma/portal/checkout/auth` | same, for a signed-in subscriber (Bearer JWT; subscriber resolved server-side) |
| GET | `/api/v1/magma/portal/checkout/{id}` | poll payment/provisioning |
| POST | `/api/v1/magma/portal/checkout/{id}/login` | server-side hotspot login |
| POST | `/api/v1/magma/portal/vouchers/redeem` | redeem voucher |
| POST | `/api/v1/magma/portal/tickets` | report a problem |
| POST | `/api/v1/magma/portal/agents/login` | agent app login |
| POST | `/api/v1/magma/portal/agents/pin/reset/request` | agent OTP |
| POST | `/api/v1/magma/portal/agents/pin/reset` | complete reset |
| POST | `/api/v1/magma/portal/auth/password/request` | SMS code to set/reset a password |
| POST | `/api/v1/magma/portal/auth/password` | verify the code, set the password, project it |
| POST | `/api/v1/magma/portal/auth/login` | MSISDN + password login (optional gateway login) |
| POST | `/api/v1/magma/portal/auth/pin/request` | SMS code to set/reset a PIN |
| POST | `/api/v1/magma/portal/auth/pin` | verify the code, set the PIN (4-8 digits) |
| POST | `/api/v1/magma/portal/auth/pin/login` | MSISDN (username) + PIN login; returns a subscriber JWT |
| GET | `/api/v1/magma/portal/account` | balance, bundles, expiry, recent debits (Bearer token: PIN JWT or legacy HMAC token) |

Webhooks (called by providers/devices):

| Method | Path |
| --- | --- |
| POST | `/api/v1/magma/webhooks/hubtel/checkout` |
| POST | `/api/v1/magma/webhooks/paystack/checkout` |
| POST | `/api/v1/magma/webhooks/hubtel/settlement` |
| POST | `/api/v1/magma/webhooks/device/hello` |
| POST | `/api/v1/magma/webhooks/device/{id}/heartbeat` |

Admin (`ClientId` / `ClientSecret` headers, same keys as the rest of the API):
`/api/v1/magma/admin/…` — zones, plans, subscribers, subscriptions, money,
devices, vouchers, agents, alerts, monitoring, reports, tickets, work orders,
staff, audit, outbox. Subscriber accounts add three:
`GET subscribers/{id}/account`, `POST subscribers/{id}/bundles` (credit),
`POST subscribers/{id}/credential/refresh` (re-project + CoA).

Internal: `/api/v1/magma/internal/jobs/{ten-minute,hourly,daily,register-schedules}`
with `X-Magma-Internal-Secret`.

## 8. Money and tax

Prices are tax-inclusive by default. At checkout the API splits each amount into
net / VAT 15% / NHIL 2.5% / GETFund 2.5% and stores `tax_breakdown` on
`magma_transactions`. Reports group by day/plan/zone/method/agent and export
CSV.

Provider callbacks are **verification-first**: the API re-queries Hubtel or
Paystack before provisioning, then activates exactly once. Sandbox mode
(`custom_config.magma_net.sandboxPayments: true` in `config.json`) skips the provider round-trip.

## 9. Operations

* Alerts surface in `/admin/alerts`; device offline/online transitions raise
  `DEVICE_OFFLINE` / `DEVICE_ONLINE`.
* `/admin/monitoring/health` returns device counts, open alerts, outbox backlog,
  DB latency and Redis state.
* Outbox events (`RADIUS_PROVISION`, `SUBSCRIPTION_ENDED`, `SMS_SEND`,
  `SMS_RAW`) retry with exponential backoff; dead events can be retried from
  `/admin/outbox/{id}/retry`.
* `magma_prune_old_rows()` and `magma_close_stale_sessions()` should run nightly
  (they are created by `0004_partitioning.sql`; with a plain `magma_sessions`
  table use the cron `DELETE` from section 1 instead).

## 10. Compliance checklist

* NCA **Internet Hotspot** authorisation (unlicensed spectrum, max three
  administrative districts, five years) or an ISP/Regional ISP/Internet Reseller
  class above that footprint.
* Data Protection Commission registration under Act 843; capture consent
  (`magma_subscribers.consent_at/consent_version`) and store Ghana Card numbers
  encrypted only (`ghana_card_ciphertext`), with `ghana_card_masked` for display.
* Keep the `magma_audit_log` table — it records every admin action.
