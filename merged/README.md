# GCTU Campus Eats

A campus food ordering system: students browse menus and pay by Mobile
Money or card (via Paystack), vendors log in with a generated Merchant ID
to manage their menu and see live sales.

**Stack, deliberately minimal:** C++20 (Crow REST framework, in-memory
storage, libcurl, OpenSSL) + plain HTML + plain JavaScript. No SQL, no
CSS files, no external frameworks on either side.

This was built and test-run end-to-end already (vendor onboarding → login
→ add food → student checkout → Paystack demo payment → sales dashboard →
order status update all verified working).

## Why no database

All data lives in RAM, in `Store` (`src/store/Store.hpp/.cpp`) — a set of
`std::vector`s guarded by a mutex, searched with STL algorithms like
`std::find_if` instead of SQL queries. That means:
- Data resets every time the server restarts. Fine for a presentation;
  not what you'd ship to production.
- Every "query" is plain C++ — a good way to actually see and explain
  STL usage (`find_if`, lambdas, `optional`) in your presentation, since
  there's no SQL layer hiding the logic.

## How it works (for your presentation)

```
Student browser --fetch()--> Crow REST API (C++) --in-memory--> Store (std::vector)
                                    |
                                    +--- libcurl ---> Paystack API
                                                       (split payment settles
                                                        into the VENDOR's own
                                                        Paystack subaccount)
```

Key design decisions to mention:
- **MVC-style separation**: `controllers/` handle HTTP, `store/Store`
  handles all data access, `utils/` handles cross-cutting concerns
  (PIN hashing, Paystack integration).
- **PINs hashed with SHA-256** (via OpenSSL's EVP API), never stored in
  plaintext.
- **Server-side price recalculation at checkout** — the frontend's cart
  total is never trusted; the backend re-looks-up each food's real price
  before charging.
- **Vendor identity split in two**: `merchant_id` (your platform's login
  ID, auto-generated) vs `paystack_subaccount_code` (the vendor's real
  Paystack subaccount — this is what actually receives the money via
  Paystack's split-payment feature).
- **Thread safety**: Crow serves requests on multiple threads; `Store`
  locks a single mutex per operation. Coarse-grained but simple and
  correct — worth naming as a trade-off vs. per-resource locking.

## Windows setup

You need: Visual Studio Build Tools (C++ workload), CMake, and vcpkg.

```powershell
# 1. Install vcpkg (one-time, if you don't have it)
cd C:\
git clone https://github.com/microsoft/vcpkg.git
cd vcpkg
.\bootstrap-vcpkg.bat
.\vcpkg integrate install

# 2. Install the libraries this project needs (no sqlite3 anymore)
.\vcpkg install curl openssl boost-asio

# 3. Build the project (from the project folder)
cd path\to\gctu-food-delivery
mkdir build
cd build
cmake .. -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake
cmake --build . --config Release
```

Then run the resulting `gctu_server.exe` **from the project's root folder**
(not from inside `build/`), because it looks for `frontend/` using relative
paths:

```powershell
cd ..
.\build\Release\gctu_server.exe
```

Open **http://localhost:18080** (student site) and
**http://localhost:18080/vendor** (vendor portal) in your browser.

## Demo script for your presentation

1. Use Postman (or curl) to hit `POST /admin/vendors` with a vendor's
   details — it returns a Merchant ID.
2. Log in at `/vendor` with that Merchant ID + PIN → add a food item.
3. Go to `/` (student site) → the food appears in the menu → add to cart
   → checkout → redirected to Paystack (demo mode: a fake URL is
   returned instead, since no live key is configured — see below).
4. Vendor updates the order status (Accept → Cooking → Ready → Completed)
   live from the dashboard.

## Connecting real Paystack payments

**Important: you have LIVE Paystack keys. Switch to TEST keys in your
Paystack dashboard for development/demo** (there's a Test/Live toggle) —
live keys move real money, test keys don't.

Right now, with no key set, `PaystackService` runs in **demo mode**: it
fabricates a fake `authorization_url` so the whole flow is demoable
without hitting Paystack's real servers at all.

**To go live (or go to test mode):**
1. Get your Client ID isn't needed for Paystack — just your **Secret Key**
   (starts `sk_test_...` for test mode, `sk_live_...` for live) from your
   Paystack dashboard → Settings → API Keys & Webhooks.
2. Each vendor needs their own Paystack **subaccount** (create one via
   the Paystack dashboard, or the Create Subaccount API, using their bank
   account details) — the resulting `subaccount_code` (e.g. `ACCT_xxxx`)
   goes into `paystack_subaccount_code` when you onboard them via
   `POST /admin/vendors`.
3. Set environment variables before running the server:
   ```powershell
   $env:PAYSTACK_SECRET_KEY="sk_test_xxxxxxxxxxxx"
   $env:APP_BASE_URL="https://your-public-url.ngrok-free.app"
   .\build\Release\gctu_server.exe
   ```
   **`APP_BASE_URL` must be publicly reachable** for the webhook
   (`/webhook/paystack/callback`) to receive Paystack's server-to-server
   confirmation — `localhost` won't work. For local demo, run
   [ngrok](https://ngrok.com):
   ```powershell
   ngrok http 18080
   ```
   and set that URL both as `APP_BASE_URL` **and** as the webhook URL in
   your Paystack dashboard (Settings → API Keys & Webhooks → Webhook URL
   → `https://xxxx.ngrok-free.app/webhook/paystack/callback`).

No code changes needed beyond that — `PaystackService` automatically
switches from demo mode to real API calls once `PAYSTACK_SECRET_KEY` exists.

**Security note worth mentioning in your presentation:** unlike some
payment providers, Paystack DOES cryptographically sign its webhooks —
the `x-paystack-signature` header is an HMAC-SHA512 of the raw request
body using your secret key. `PaystackService::verifyWebhookSignature`
recomputes this and rejects anything that doesn't match, so a forged
callback can't fake a payment. On top of that, `PaymentController` also
cross-checks the amount and calls Paystack's own Verify Transaction API
before marking anything "paid" — defense in depth.

## API reference

| Method | Route | Purpose |
|---|---|---|
| POST | `/admin/vendors` | Onboard a vendor, generates Merchant ID |
| POST | `/vendor/login` | Vendor login (merchant_id + pin) |
| GET | `/vendor/<merchant_id>/sales` | Vendor's orders + total revenue |
| POST | `/vendor/<merchant_id>/foods` | Vendor adds a menu item |
| GET | `/foods` | Public menu listing |
| POST | `/checkout` | Student places order, starts a Paystack transaction |
| POST | `/webhook/paystack/callback` | Paystack calls this after payment completes/fails |
| GET | `/order/<id>/status` | Check an order's status + payment status |
| PUT | `/order/<id>/status` | Vendor updates an order's status |

## What's intentionally left out (mention as "future work")

Persistent storage, JWT auth, WebSocket live updates, delivery/rider
module, admin dashboard UI, promo codes, ratings — all deferred so this
slice stays small enough to be rock-solid for a presentation.
