// ============================================================
// GCTU Campus Eats — single-file build.
// ------------------------------------------------------------
// Everything that used to live across Store.hpp/.cpp,
// Security.hpp/.cpp, PaystackService.hpp/.cpp, the four
// controllers, and main.cpp is combined here, in the order each
// piece depends on the one before it:
//
//   1. Store        (data model + in-memory persistence)
//   2. Security      (merchant IDs, PIN hashing)
//   3. PaystackService (payment provider integration)
//   4. Controllers   (route handlers, one section each)
//   5. main()
//
// Functionally identical to the original multi-file version —
// this reorganization is purely about file count, not behavior.
// ============================================================

#include "crow_all.h"

#include <string>
#include <vector>
#include <optional>
#include <mutex>
#include <algorithm>
#include <random>
#include <sstream>
#include <iomanip>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <fstream>
#include <iostream>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <curl/curl.h>

// ============================================================
// 1. STORE — in-memory data store.
// ------------------------------------------------------------
// No SQL, no database file — every table from the old schema is
// just a std::vector of a plain struct, searched with STL
// algorithms (std::find_if). This means:
//   - All data lives in RAM and is lost when the server restarts.
//     Fine for a class presentation; NOT what you'd ship to
//     production (there you'd want SQLite/Postgres back).
//   - Every lookup that used to be "SELECT ... WHERE x = ?" is now
//     std::find_if(vector.begin(), vector.end(), [&](auto& item){
//         return item.someField == value;
//     });
//     This is one of the most common STL patterns in real C++ code —
//     worth understanding well beyond just this project.
//   - Thread safety: Crow serves requests on multiple threads, so
//     every Store method locks `mutex` for its whole duration. This
//     is coarse-grained locking (the WHOLE store locks, not just the
//     one vector being touched) — simple and safe, though a
//     production system might use finer-grained locks per table for
//     better throughput under heavy load. Worth mentioning as a
//     trade-off in your presentation.
// ============================================================

struct Vendor {
    int id = 0;
    std::string businessName;
    std::string merchantId;              // login id for OUR dashboard, e.g. GCTU-VND-0472
    std::string pinHash;                 // SHA-256 hash, never plaintext
    std::string paystackSubaccountCode;   // vendor's real Paystack subaccount (ACCT_xxxx)
    std::string locationOnCampus;
    bool isApproved = true;
};

struct Food {
    int id = 0;
    int vendorId = 0;
    std::string name;
    std::string description;
    double priceGhs = 0.0;
    bool isAvailable = true;
};

struct Student {
    int id = 0;
    std::string fullName;
    std::string indexNumber;
    std::string phoneNumber;
    std::string email;
};

struct OrderItem {
    int foodId = 0;
    std::string foodName;   // snapshotted at order time so history reads fine
                             // even if the vendor later renames/removes the food
    int quantity = 0;
    double unitPriceGhs = 0.0;
};

struct Order {
    int id = 0;
    int studentId = 0;
    int vendorId = 0;
    std::string status = "pending"; // pending, accepted, cooking, ready, completed, rejected
    double totalAmountGhs = 0.0;
    std::vector<OrderItem> items;
};

struct Payment {
    int id = 0;
    int orderId = 0;
    std::string clientReference;       // our own reference, sent to Paystack, echoed back in the webhook
    std::string accessCode;
    std::string paystackTransactionId; // filled in once the webhook confirms payment
    double amountGhs = 0.0;
    std::string status = "initiated";  // initiated, paid, failed
};

class Store {
public:
    // Vendors
    Vendor createVendor(const std::string& businessName, const std::string& pinHash,
                         const std::string& paystackSubaccountCode, const std::string& location);
    std::optional<Vendor> findVendorByMerchantId(const std::string& merchantId);
    std::optional<Vendor> findVendorById(int id);

    // Foods
    Food addFood(int vendorId, const std::string& name, const std::string& description, double priceGhs);
    std::vector<Food> listAvailableFoods();
    std::optional<Food> findFoodById(int id);

    // Students
    Student findOrCreateStudent(const std::string& fullName, const std::string& indexNumber,
                                 const std::string& phoneNumber, const std::string& email);
    std::optional<Student> findStudentById(int id);

    // Orders
    Order createOrder(int studentId, int vendorId, const std::vector<OrderItem>& items, double total);
    std::optional<Order> findOrderById(int id);
    std::vector<Order> listOrdersForVendor(int vendorId);
    bool updateOrderStatus(int orderId, const std::string& newStatus);

    // Payments
    Payment createPayment(int orderId, const std::string& clientReference,
                           const std::string& accessCode, double amountGhs, const std::string& status);
    std::optional<Payment> findPaymentByClientReference(const std::string& clientReference);
    std::optional<Payment> findPaymentByOrderId(int orderId);
    bool updatePaymentStatus(const std::string& clientReference, const std::string& newStatus,
                              const std::string& transactionId);

private:
    std::mutex mutex_;

    std::vector<Vendor> vendors_;
    std::vector<Food> foods_;
    std::vector<Student> students_;
    std::vector<Order> orders_;
    std::vector<Payment> payments_;

    int nextVendorId_ = 1;
    int nextFoodId_ = 1;
    int nextStudentId_ = 1;
    int nextOrderId_ = 1;
    int nextPaymentId_ = 1;
};

// ------------------------------------------------------------
// Vendors
// ------------------------------------------------------------
Vendor Store::createVendor(const std::string& businessName, const std::string& pinHash,
                            const std::string& paystackSubaccountCode, const std::string& location) {
    std::lock_guard<std::mutex> lock(mutex_);
    Vendor v;
    v.id = nextVendorId_++;
    v.businessName = businessName;
    v.pinHash = pinHash;
    v.paystackSubaccountCode = paystackSubaccountCode;
    v.locationOnCampus = location;
    v.isApproved = true;

    // Generate the vendor's login Merchant ID here, inline, so every vendor
    // that exists in the store is guaranteed to have one — no separate
    // "did we forget to assign an id" bug class to worry about.
    v.merchantId = "GCTU-VND-" + std::to_string(1000 + (v.id * 137) % 9000);

    vendors_.push_back(v);
    return v;
}

std::optional<Vendor> Store::findVendorByMerchantId(const std::string& merchantId) {
    std::lock_guard<std::mutex> lock(mutex_);
    // std::find_if scans the vector applying the lambda to each element,
    // returning an iterator to the first match (or end() if none found).
    auto it = std::find_if(vendors_.begin(), vendors_.end(),
                            [&](const Vendor& v) { return v.merchantId == merchantId; });
    if (it == vendors_.end()) return std::nullopt;
    return *it; // returns a COPY — safe to hand back outside the lock
}

std::optional<Vendor> Store::findVendorById(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(vendors_.begin(), vendors_.end(),
                            [&](const Vendor& v) { return v.id == id; });
    if (it == vendors_.end()) return std::nullopt;
    return *it;
}

// ------------------------------------------------------------
// Foods
// ------------------------------------------------------------
Food Store::addFood(int vendorId, const std::string& name, const std::string& description, double priceGhs) {
    std::lock_guard<std::mutex> lock(mutex_);
    Food f;
    f.id = nextFoodId_++;
    f.vendorId = vendorId;
    f.name = name;
    f.description = description;
    f.priceGhs = priceGhs;
    f.isAvailable = true;
    foods_.push_back(f);
    return f;
}

std::vector<Food> Store::listAvailableFoods() {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Food> result;
    // std::copy_if would also work here; a plain loop is clearer for a
    // teaching example of what copy_if does under the hood.
    for (const auto& f : foods_) {
        if (f.isAvailable) result.push_back(f);
    }
    return result;
}

std::optional<Food> Store::findFoodById(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(foods_.begin(), foods_.end(),
                            [&](const Food& f) { return f.id == id; });
    if (it == foods_.end()) return std::nullopt;
    return *it;
}

// ------------------------------------------------------------
// Students
// ------------------------------------------------------------
Student Store::findOrCreateStudent(const std::string& fullName, const std::string& indexNumber,
                                    const std::string& phoneNumber, const std::string& email) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(students_.begin(), students_.end(),
                            [&](const Student& s) { return s.indexNumber == indexNumber; });
    if (it != students_.end()) return *it;

    Student s;
    s.id = nextStudentId_++;
    s.fullName = fullName;
    s.indexNumber = indexNumber;
    s.phoneNumber = phoneNumber;
    s.email = email;
    students_.push_back(s);
    return s;
}

std::optional<Student> Store::findStudentById(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(students_.begin(), students_.end(),
                            [&](const Student& s) { return s.id == id; });
    if (it == students_.end()) return std::nullopt;
    return *it;
}

// ------------------------------------------------------------
// Orders
// ------------------------------------------------------------
Order Store::createOrder(int studentId, int vendorId, const std::vector<OrderItem>& items, double total) {
    std::lock_guard<std::mutex> lock(mutex_);
    Order o;
    o.id = nextOrderId_++;
    o.studentId = studentId;
    o.vendorId = vendorId;
    o.status = "pending";
    o.totalAmountGhs = total;
    o.items = items;
    orders_.push_back(o);
    return o;
}

std::optional<Order> Store::findOrderById(int id) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(orders_.begin(), orders_.end(),
                            [&](const Order& o) { return o.id == id; });
    if (it == orders_.end()) return std::nullopt;
    return *it;
}

std::vector<Order> Store::listOrdersForVendor(int vendorId) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Order> result;
    for (const auto& o : orders_) {
        if (o.vendorId == vendorId) result.push_back(o);
    }
    // Most recent first — nicer for a "sales dashboard" to read top-down.
    std::sort(result.begin(), result.end(), [](const Order& a, const Order& b) { return a.id > b.id; });
    return result;
}

bool Store::updateOrderStatus(int orderId, const std::string& newStatus) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(orders_.begin(), orders_.end(),
                            [&](const Order& o) { return o.id == orderId; });
    if (it == orders_.end()) return false;
    it->status = newStatus;
    return true;
}

// ------------------------------------------------------------
// Payments
// ------------------------------------------------------------
Payment Store::createPayment(int orderId, const std::string& clientReference,
                              const std::string& accessCode, double amountGhs, const std::string& status) {
    std::lock_guard<std::mutex> lock(mutex_);
    Payment p;
    p.id = nextPaymentId_++;
    p.orderId = orderId;
    p.clientReference = clientReference;
    p.accessCode = accessCode;
    p.amountGhs = amountGhs;
    p.status = status;
    payments_.push_back(p);
    return p;
}

std::optional<Payment> Store::findPaymentByClientReference(const std::string& clientReference) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(payments_.begin(), payments_.end(),
                            [&](const Payment& p) { return p.clientReference == clientReference; });
    if (it == payments_.end()) return std::nullopt;
    return *it;
}

std::optional<Payment> Store::findPaymentByOrderId(int orderId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(payments_.begin(), payments_.end(),
                            [&](const Payment& p) { return p.orderId == orderId; });
    if (it == payments_.end()) return std::nullopt;
    return *it;
}

bool Store::updatePaymentStatus(const std::string& clientReference, const std::string& newStatus,
                                 const std::string& transactionId) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = std::find_if(payments_.begin(), payments_.end(),
                            [&](const Payment& p) { return p.clientReference == clientReference; });
    if (it == payments_.end()) return false;
    it->status = newStatus;
    it->paystackTransactionId = transactionId;
    return true;
}

// ============================================================
// 2. SECURITY
// ------------------------------------------------------------
// Two responsibilities, both small and single-purpose (SRP):
//
// 1. generateMerchantId() — creates the human-typeable login ID
//    a vendor uses on OUR dashboard (e.g. "GCTU-VND-0472"). This
//    is NOT their password — it's an identifier, like a username,
//    handed out by the admin when the vendor is approved.
//
// 2. hashPin() — PINs are never stored in plaintext. We hash with
//    SHA-256 here for simplicity in a class project. In a real
//    production system you'd use bcrypt/argon2 (slow-by-design,
//    resistant to brute force) instead of a fast hash like SHA-256 —
//    worth mentioning in your presentation as a known trade-off.
// ============================================================

namespace Security {
    // Generates e.g. "GCTU-VND-0472" — random 4-digit suffix.
    std::string generateMerchantId();

    // SHA-256 hash of the PIN, returned as a hex string.
    std::string hashPin(const std::string& pin);

    // Convenience: does this raw PIN match this stored hash?
    bool verifyPin(const std::string& pin, const std::string& storedHash);
}

namespace Security {

std::string generateMerchantId() {
    // std::random_device + mt19937 = a proper (non-predictable-enough-for-crypto,
    // but fine-for-IDs) random number source. Never use rand()/srand(time()) —
    // it's predictable and a beginner mistake worth calling out in your demo.
    static std::random_device rd;
    static std::mt19937 gen(rd());
    std::uniform_int_distribution<int> dist(1000, 9999);

    std::ostringstream oss;
    oss << "GCTU-VND-" << dist(gen);
    return oss.str();
}

std::string hashPin(const std::string& pin) {
    unsigned char hash[EVP_MAX_MD_SIZE];
    unsigned int hashLen = 0;

    // EVP_* is the modern OpenSSL 3.0 API. The older SHA256_Init/Update/Final
    // functions are deprecated — using EVP is the "why this over alternatives"
    // detail worth mentioning in your presentation.
    EVP_MD_CTX* ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr);
    EVP_DigestUpdate(ctx, pin.c_str(), pin.size());
    EVP_DigestFinal_ex(ctx, hash, &hashLen);
    EVP_MD_CTX_free(ctx);

    std::ostringstream oss;
    for (unsigned int i = 0; i < hashLen; ++i) {
        oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(hash[i]);
    }
    return oss.str();
}

bool verifyPin(const std::string& pin, const std::string& storedHash) {
    return hashPin(pin) == storedHash;
}

} // namespace Security

// ============================================================
// 3. PAYSTACK SERVICE
// ------------------------------------------------------------
// Wraps Paystack's Transactions API + their Split Payments feature.
//
// Money routing model (this is the Paystack equivalent of what we
// had with Hubtel's merchant account, but built on their own
// primitive — "subaccounts"):
//   - Your platform has ONE Paystack account (the "main account"),
//     authenticated by YOUR secret key.
//   - Each vendor gets their own Paystack SUBACCOUNT (created once,
//     via the Paystack dashboard or the Create Subaccount API — this
//     project stores the resulting code as vendors.paystack_subaccount_code).
//   - When we initialize a transaction, we pass that vendor's
//     subaccount code. Paystack automatically splits the settlement:
//     the vendor's bank account gets their share directly, we never
//     hold or move the vendor's money ourselves.
//
// Two API calls matter here:
//   1. initializeTransaction() -> POST /transaction/initialize
//      Returns an authorization_url. We redirect the student's
//      browser there — Paystack's hosted page handles MoMo, cards,
//      bank transfer, everything, so we never touch card/MoMo
//      numbers directly (this also keeps us out of PCI-DSS scope).
//   2. verifyTransaction() -> GET /transaction/verify/:reference
//      Paystack's own recommendation: don't trust the webhook alone —
//      after receiving it, call verify to double-check the transaction
//      really did succeed, straight from their servers.
//
// Webhook signature verification (verifyWebhookSignature) is real
// HMAC-SHA512 verification using your secret key — unlike some
// providers, Paystack DOES sign webhooks, so we can cryptographically
// prove a callback really came from them and wasn't forged.
//
// Credentials: PAYSTACK_SECRET_KEY read from an environment variable.
// If unset, initializeTransaction() runs in DEMO MODE (fabricates a
// authorization_url so the full flow is demoable with no live account).
// ============================================================

struct PaystackInitResult {
    bool success;
    std::string authorizationUrl;  // redirect the student's browser here
    std::string accessCode;
    std::string message;
};

struct PaystackVerifyResult {
    bool success;
    std::string status;        // "success", "failed", "abandoned", etc.
    double amountGhs;
    std::string message;
};

namespace PaystackService {
    // amountGhs in whole cedis (e.g. 25.50) — converted to pesewas (x100) internally,
    // since Paystack's API works in the smallest currency unit.
    PaystackInitResult initializeTransaction(double amountGhs,
                                              const std::string& email,
                                              const std::string& reference,
                                              const std::string& callbackUrl,
                                              const std::string& vendorSubaccountCode);

    PaystackVerifyResult verifyTransaction(const std::string& reference);

    // rawBody must be the EXACT, unparsed request body — HMAC verification
    // breaks if the JSON is re-serialized/reformatted first.
    bool verifyWebhookSignature(const std::string& rawBody, const std::string& signatureHeader);
}

namespace {
    size_t writeCallback(void* contents, size_t size, size_t nmemb, std::string* out) {
        out->append(static_cast<char*>(contents), size * nmemb);
        return size * nmemb;
    }

    std::string toHex(const unsigned char* data, unsigned int len) {
        std::ostringstream oss;
        for (unsigned int i = 0; i < len; ++i) {
            oss << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(data[i]);
        }
        return oss.str();
    }

    std::string fakeReferenceSuffix() {
        static std::random_device rd;
        static std::mt19937 gen(rd());
        std::uniform_int_distribution<long long> dist(100000000LL, 999999999LL);
        return "demo" + std::to_string(dist(gen));
    }

    // Shared GET/POST helper against api.paystack.co with Bearer auth.
    std::string paystackRequest(const std::string& url, const std::string& secretKey,
                                 const std::string& jsonBody, bool isPost, long& httpCodeOut) {
        CURL* curl = curl_easy_init();
        std::string responseBody;
        if (!curl) return responseBody;

        struct curl_slist* headers = nullptr;
        headers = curl_slist_append(headers, ("Authorization: Bearer " + secretKey).c_str());
        headers = curl_slist_append(headers, "Content-Type: application/json");

        curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
        curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
        if (isPost) {
            curl_easy_setopt(curl, CURLOPT_POST, 1L);
            curl_easy_setopt(curl, CURLOPT_POSTFIELDS, jsonBody.c_str());
        }
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeCallback);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, &responseBody);
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);

        curl_easy_perform(curl);
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCodeOut);

        curl_slist_free_all(headers);
        curl_easy_cleanup(curl);
        return responseBody;
    }
}

namespace PaystackService {

PaystackInitResult initializeTransaction(double amountGhs,
                                          const std::string& email,
                                          const std::string& reference,
                                          const std::string& callbackUrl,
                                          const std::string& vendorSubaccountCode) {

    const char* secretKey = std::getenv("PAYSTACK_SECRET_KEY");

    // --- DEMO MODE: no live Paystack secret key configured ---
    if (!secretKey) {
        std::cout << "[PaystackService] DEMO MODE (no PAYSTACK_SECRET_KEY set). "
                  << "Would initialize GHS " << amountGhs << " -> subaccount "
                  << vendorSubaccountCode << ", ref " << reference << "\n";
        std::string fakeCode = fakeReferenceSuffix();
        return PaystackInitResult{
            true,
            "https://checkout.paystack.com/" + fakeCode,
            fakeCode,
            "Demo checkout simulated (no live PAYSTACK_SECRET_KEY configured)"
        };
    }

    // Paystack works in the smallest currency unit (pesewas for GHS): GHS 25.50 -> 2550
    long long amountPesewas = static_cast<long long>(amountGhs * 100 + 0.5);

    crow::json::wvalue payload;
    payload["email"] = email;
    payload["amount"] = amountPesewas;
    payload["currency"] = "GHS";
    payload["reference"] = reference;
    payload["callback_url"] = callbackUrl;
    if (!vendorSubaccountCode.empty()) {
        payload["subaccount"] = vendorSubaccountCode;
        // Platform's main account bears the Paystack transaction fee by default,
        // so the vendor's subaccount share isn't eaten into by processing fees.
        payload["bearer"] = "account";
    }

    long httpCode = 0;
    std::string responseBody = paystackRequest(
        "https://api.paystack.co/transaction/initialize",
        secretKey, payload.dump(), true, httpCode
    );

    auto json = crow::json::load(responseBody);
    if (!json || !json.has("status") || !static_cast<bool>(json["status"].b())) {
        std::string msg = (json && json.has("message")) ? std::string(json["message"].s())
                                                          : ("Paystack init failed (HTTP " + std::to_string(httpCode) + ")");
        return PaystackInitResult{ false, "", "", msg };
    }

    auto data = json["data"];
    return PaystackInitResult{
        true,
        std::string(data["authorization_url"].s()),
        std::string(data["access_code"].s()),
        "Checkout initiated"
    };
}

PaystackVerifyResult verifyTransaction(const std::string& reference) {
    const char* secretKey = std::getenv("PAYSTACK_SECRET_KEY");
    if (!secretKey) {
        // Demo mode: nothing to verify against a real server — assume success
        // so the rest of the demo flow (webhook already told us "paid") proceeds.
        return PaystackVerifyResult{ true, "success", 0.0, "Demo mode — verification skipped" };
    }

    long httpCode = 0;
    std::string responseBody = paystackRequest(
        "https://api.paystack.co/transaction/verify/" + reference,
        secretKey, "", false, httpCode
    );

    auto json = crow::json::load(responseBody);
    if (!json || !json.has("data")) {
        return PaystackVerifyResult{ false, "", 0.0, "Verify request failed (HTTP " + std::to_string(httpCode) + ")" };
    }

    auto data = json["data"];
    std::string status = data.has("status") ? std::string(data["status"].s()) : "unknown";
    double amountGhs = data.has("amount") ? (data["amount"].d() / 100.0) : 0.0;

    return PaystackVerifyResult{ true, status, amountGhs, "Verified" };
}

bool verifyWebhookSignature(const std::string& rawBody, const std::string& signatureHeader) {
    const char* secretKey = std::getenv("PAYSTACK_SECRET_KEY");
    if (!secretKey) {
        // Demo mode: no real secret key exists to verify against, so there's
        // nothing to check — the demo webhook test script isn't a real
        // Paystack call anyway. Real deployments must NEVER skip this check.
        return true;
    }
    if (signatureHeader.empty()) return false;

    unsigned char* result = nullptr;
    unsigned int resultLen = 0;

    // HMAC-SHA512 of the raw body, keyed with our Paystack secret key —
    // this is exactly what Paystack computes on their end before sending
    // the x-paystack-signature header, so a match proves authenticity.
    result = HMAC(EVP_sha512(),
                   secretKey, static_cast<int>(std::strlen(secretKey)),
                   reinterpret_cast<const unsigned char*>(rawBody.data()), rawBody.size(),
                   nullptr, &resultLen);

    if (!result) return false;
    std::string computedSignature = toHex(result, resultLen);
    return computedSignature == signatureHeader;
}

} // namespace PaystackService

// ============================================================
// 4. CONTROLLERS — route handlers
// ============================================================

// ------------------------------------------------------------
// 4a. Food controller — public menu listing for the student site.
// ------------------------------------------------------------
void registerFoodRoutes(crow::SimpleApp& app, Store& store) {

    // ------------------------------------------------------------
    // GET /foods
    // Public menu listing. Attaches the vendor's business name to
    // each food (the old SQL JOIN, now just a second lookup per item —
    // fine at this data size; a production system with thousands of
    // foods would want an index rather than a linear scan per row).
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/foods")
    ([&store]() {
        auto foods = store.listAvailableFoods();

        crow::json::wvalue::list list;
        for (auto& f : foods) {
            auto vendor = store.findVendorById(f.vendorId);
            if (!vendor || !vendor->isApproved) continue;

            crow::json::wvalue item;
            item["id"] = f.id;
            item["name"] = f.name;
            item["description"] = f.description;
            item["price_ghs"] = f.priceGhs;
            item["vendor_id"] = f.vendorId;
            item["vendor_name"] = vendor->businessName;
            list.push_back(std::move(item));
        }

        crow::json::wvalue res;
        res["foods"] = std::move(list);
        return crow::response(200, res);
    });
}

// ------------------------------------------------------------
// 4b. Order controller — checkout (creates order + starts a
// Paystack transaction split to the vendor's subaccount) and
// order status tracking/updates.
// ------------------------------------------------------------
void registerOrderRoutes(crow::SimpleApp& app, Store& store) {

    // ------------------------------------------------------------
    // POST /checkout
    // Body:
    // {
    //   "student": { "full_name": "...", "index_number": "...",
    //                "phone_number": "0244...", "email": "optional" },
    //   "vendor_id": 1,
    //   "items": [ { "food_id": 3, "quantity": 2 }, ... ]
    // }
    //
    // Flow:
    //   1. Find-or-create the student.
    //   2. Re-look-up each food's CURRENT price from the store — never
    //      trust a price sent from the frontend.
    //   3. Create the order with the true, server-computed total.
    //   4. Ask Paystack to initialize a transaction, split to the
    //      vendor's own subaccount.
    //   5. Record the payment attempt (status "initiated" until the
    //      webhook confirms it).
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/checkout").methods(crow::HTTPMethod::POST)
    ([&store](const crow::request& req) {
        auto body = crow::json::load(req.body);
        if (!body || !body.has("student") || !body.has("vendor_id") || !body.has("items")) {
            return crow::response(400, "{\"error\":\"student, vendor_id, and items are required\"}");
        }

        auto studentJson = body["student"];
        std::string fullName = studentJson["full_name"].s();
        std::string indexNumber = studentJson["index_number"].s();
        std::string phoneNumber = studentJson["phone_number"].s();
        // Paystack requires an email per transaction. If the student didn't
        // give one, synthesize a placeholder from their index number —
        // fine for a demo; a real deployment would just require the field.
        std::string email = studentJson.has("email") && !std::string(studentJson["email"].s()).empty()
            ? std::string(studentJson["email"].s())
            : (indexNumber + "@students.gctu.edu.gh");

        int vendorId = body["vendor_id"].i();

        auto vendor = store.findVendorById(vendorId);
        if (!vendor || !vendor->isApproved) {
            return crow::response(404, "{\"error\":\"Vendor not found or not approved\"}");
        }

        Student student = store.findOrCreateStudent(fullName, indexNumber, phoneNumber, email);

        // --- validate items and compute the REAL total from the store ---
        auto itemsJson = body["items"];
        double total = 0.0;
        std::vector<OrderItem> lineItems;

        for (size_t i = 0; i < itemsJson.size(); ++i) {
            int foodId = itemsJson[i]["food_id"].i();
            int qty = itemsJson[i]["quantity"].i();
            if (qty <= 0) continue;

            auto food = store.findFoodById(foodId);
            if (!food || food->vendorId != vendorId || !food->isAvailable) {
                return crow::response(400, ("{\"error\":\"Food id " + std::to_string(foodId) + " not available from this vendor\"}"));
            }

            total += food->priceGhs * qty;
            lineItems.push_back(OrderItem{ foodId, food->name, qty, food->priceGhs });
        }

        if (lineItems.empty()) {
            return crow::response(400, "{\"error\":\"No valid items in cart\"}");
        }

        Order order = store.createOrder(student.id, vendorId, lineItems, total);

        // --- build a unique reference for Paystack (their docs recommend uniqueness per attempt) ---
        static std::random_device rd;
        static std::mt19937 gen(rd());
        std::uniform_int_distribution<int> suffixDist(1000, 9999);
        std::string clientReference = "GCTU" + std::to_string(order.id) + "-" + std::to_string(suffixDist(gen));

        // callback_url: where Paystack sends the browser back after payment.
        // (The webhook — the server-to-server confirmation — is configured
        // separately in the Paystack dashboard, pointed at APP_BASE_URL +
        // /webhook/paystack/callback.)
        const char* baseUrlEnv = std::getenv("APP_BASE_URL");
        std::string baseUrl = baseUrlEnv ? baseUrlEnv : "http://localhost:18080";
        std::string callbackUrl = baseUrl + "/?order=" + std::to_string(order.id) + "&payment=return";

        PaystackInitResult checkout = PaystackService::initializeTransaction(
            total, email, clientReference, callbackUrl, vendor->paystackSubaccountCode
        );

        store.createPayment(order.id, clientReference, checkout.accessCode, total,
                             checkout.success ? "initiated" : "failed");

        crow::json::wvalue res;
        res["order_id"] = order.id;
        res["total_amount_ghs"] = total;
        res["payment_status"] = checkout.success ? "initiated" : "failed";
        res["payment_message"] = checkout.message;
        res["authorization_url"] = checkout.authorizationUrl; // frontend redirects here
        return crow::response(checkout.success ? 201 : 402, res);
    });

    // ------------------------------------------------------------
    // GET /order/<id>/status — used by the student's tracking page.
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/order/<int>/status")
    ([&store](int orderId) {
        auto order = store.findOrderById(orderId);
        if (!order) return crow::response(404, "{\"error\":\"Order not found\"}");

        auto payment = store.findPaymentByOrderId(orderId);

        crow::json::wvalue res;
        res["order_id"] = order->id;
        res["status"] = order->status;
        res["total_amount_ghs"] = order->totalAmountGhs;
        res["payment_status"] = payment ? payment->status : "unknown";
        res["paystack_transaction_id"] = payment ? payment->paystackTransactionId : "";
        return crow::response(200, res);
    });

    // ------------------------------------------------------------
    // PUT /order/<id>/status — vendor moves an order through its lifecycle.
    // Body: { "status": "accepted" }
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/order/<int>/status").methods(crow::HTTPMethod::PUT)
    ([&store](const crow::request& req, int orderId) {
        auto body = crow::json::load(req.body);
        if (!body || !body.has("status")) {
            return crow::response(400, "{\"error\":\"status is required\"}");
        }
        std::string newStatus = body["status"].s();
        static const std::vector<std::string> valid =
            { "pending","accepted","cooking","ready","completed","rejected" };
        if (std::find(valid.begin(), valid.end(), newStatus) == valid.end()) {
            return crow::response(400, "{\"error\":\"Invalid status value\"}");
        }

        if (!store.updateOrderStatus(orderId, newStatus)) {
            return crow::response(404, "{\"error\":\"Order not found\"}");
        }

        crow::json::wvalue res;
        res["message"] = "Order status updated";
        res["order_id"] = orderId;
        res["status"] = newStatus;
        return crow::response(200, res);
    });
}

// ------------------------------------------------------------
// 4c. Payment controller — receives Paystack's webhook after a
// student completes (or fails) payment, verifies its HMAC
// signature, and updates the in-memory store.
// ------------------------------------------------------------
void registerPaymentRoutes(crow::SimpleApp& app, Store& store) {

    // ------------------------------------------------------------
    // POST /webhook/paystack/callback
    //
    // Paystack calls this directly from their servers once a charge
    // succeeds or fails. Expected body shape:
    // {
    //   "event": "charge.success",
    //   "data": {
    //     "id": 302961,
    //     "reference": "GCTU1-4821",
    //     "amount": 5000,          <- pesewas (smallest unit)
    //     "status": "success",
    //     "currency": "GHS",
    //     ...
    //   }
    // }
    //
    // Unlike some payment providers, Paystack DOES sign this request —
    // the "x-paystack-signature" header is an HMAC-SHA512 of the raw
    // body using your secret key. We verify it FIRST, before trusting
    // anything in the body. This is real proof-of-origin, not just a
    // best-effort heuristic.
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/webhook/paystack/callback").methods(crow::HTTPMethod::POST)
    ([&store](const crow::request& req) {
        std::string signature = req.get_header_value("x-paystack-signature");

        if (!PaystackService::verifyWebhookSignature(req.body, signature)) {
            std::cout << "[Paystack webhook] Signature verification FAILED — rejecting.\n";
            return crow::response(401, "{\"error\":\"Invalid signature\"}");
        }

        auto body = crow::json::load(req.body);
        if (!body || !body.has("data")) {
            return crow::response(400, "{\"error\":\"Malformed callback\"}");
        }

        auto data = body["data"];
        std::string reference = data.has("reference") ? std::string(data["reference"].s()) : "";
        std::string status = data.has("status") ? std::string(data["status"].s()) : "";
        std::string transactionId = data.has("id") ? std::to_string(data["id"].i()) : "";
        double amountGhs = data.has("amount") ? (data["amount"].d() / 100.0) : -1.0;

        if (reference.empty()) {
            return crow::response(400, "{\"error\":\"Missing reference\"}");
        }

        auto payment = store.findPaymentByClientReference(reference);
        if (!payment) {
            std::cout << "[Paystack webhook] Unknown reference: " << reference << "\n";
            // 200 anyway — Paystack doesn't need our internal state, and an
            // error response just causes pointless retries on their side.
            return crow::response(200, "{\"message\":\"Ignored (unknown reference)\"}");
        }

        // Idempotency: only transition a payment that's still "initiated" —
        // blocks a replayed webhook from re-processing an already-settled payment.
        if (payment->status != "initiated") {
            return crow::response(200, "{\"message\":\"Already processed\"}");
        }

        // Amount sanity check — the callback's amount must match what we
        // actually charged for, guarding against a forged "paid less" event.
        if (amountGhs >= 0 && std::abs(amountGhs - payment->amountGhs) > 0.01) {
            std::cout << "[Paystack webhook] Amount mismatch for ref " << reference
                      << ": expected " << payment->amountGhs << ", got " << amountGhs << "\n";
            store.updatePaymentStatus(reference, "failed", transactionId);
            return crow::response(200, "{\"message\":\"Amount mismatch, marked failed\"}");
        }

        // Belt-and-suspenders: even though the webhook signature is verified,
        // Paystack's own docs recommend cross-checking with the Verify
        // Transaction API before fully trusting a webhook — protects against
        // e.g. a stale/duplicated event claiming success.
        PaystackVerifyResult verify = PaystackService::verifyTransaction(reference);
        std::string finalStatus = (status == "success" && verify.success && verify.status == "success")
            ? "paid" : "failed";

        store.updatePaymentStatus(reference, finalStatus, transactionId);
        std::cout << "[Paystack webhook] Order " << payment->orderId << " payment -> " << finalStatus << "\n";

        crow::json::wvalue res;
        res["message"] = "Callback processed";
        res["order_id"] = payment->orderId;
        res["payment_status"] = finalStatus;
        return crow::response(200, res);
    });
}

// ------------------------------------------------------------
// 4d. Vendor controller — vendor onboarding, merchant login, and
// the sales dashboard.
// ------------------------------------------------------------
void registerVendorRoutes(crow::SimpleApp& app, Store& store) {

    // ------------------------------------------------------------
    // POST /admin/vendors
    // Body: { "business_name": "...", "pin": "1234", "paystack_subaccount_code": "...", "location_on_campus": "..." }
    // Generates a Merchant ID and hands it back once — that's the
    // vendor's login credential for their dashboard from now on.
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/admin/vendors").methods(crow::HTTPMethod::POST)
    ([&store](const crow::request& req) {
        auto body = crow::json::load(req.body);
        if (!body || !body.has("business_name") || !body.has("pin")) {
            return crow::response(400, "{\"error\":\"business_name and pin are required\"}");
        }

        std::string businessName = body["business_name"].s();
        std::string pin = body["pin"].s();
        std::string subaccount = body.has("paystack_subaccount_code") ? std::string(body["paystack_subaccount_code"].s()) : "";
        std::string location = body.has("location_on_campus") ? std::string(body["location_on_campus"].s()) : "";

        Vendor vendor = store.createVendor(businessName, Security::hashPin(pin), subaccount, location);

        crow::json::wvalue res;
        res["message"] = "Vendor created";
        res["merchant_id"] = vendor.merchantId; // give this to the vendor — it's their login ID
        return crow::response(201, res);
    });

    // ------------------------------------------------------------
    // POST /vendor/login
    // Body: { "merchant_id": "GCTU-VND-0472", "pin": "1234" }
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/vendor/login").methods(crow::HTTPMethod::POST)
    ([&store](const crow::request& req) {
        auto body = crow::json::load(req.body);
        if (!body || !body.has("merchant_id") || !body.has("pin")) {
            return crow::response(400, "{\"error\":\"merchant_id and pin are required\"}");
        }

        std::string merchantId = body["merchant_id"].s();
        std::string pin = body["pin"].s();

        auto vendor = store.findVendorByMerchantId(merchantId);
        if (!vendor || !Security::verifyPin(pin, vendor->pinHash)) {
            return crow::response(401, "{\"error\":\"Invalid merchant ID or PIN\"}");
        }

        crow::json::wvalue res;
        res["id"] = vendor->id;
        res["business_name"] = vendor->businessName;
        res["merchant_id"] = vendor->merchantId;
        res["location_on_campus"] = vendor->locationOnCampus;
        return crow::response(200, res);
    });

    // ------------------------------------------------------------
    // GET /vendor/<merchant_id>/sales
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/vendor/<string>/sales")
    ([&store](const std::string& merchantId) {
        auto vendor = store.findVendorByMerchantId(merchantId);
        if (!vendor) return crow::response(404, "{\"error\":\"Vendor not found\"}");

        auto orders = store.listOrdersForVendor(vendor->id);

        double totalRevenue = 0.0;
        crow::json::wvalue::list orderList;
        for (auto& o : orders) {
            auto student = store.findStudentById(o.studentId);

            crow::json::wvalue item;
            item["order_id"] = o.id;
            item["status"] = o.status;
            item["total_amount_ghs"] = o.totalAmountGhs;
            item["student_name"] = student ? student->fullName : "Unknown";
            item["student_phone"] = student ? student->phoneNumber : "";
            orderList.push_back(std::move(item));
            if (o.status != "rejected") totalRevenue += o.totalAmountGhs;
        }

        crow::json::wvalue res;
        res["vendor"] = vendor->businessName;
        res["total_revenue_ghs"] = totalRevenue;
        res["orders"] = std::move(orderList);
        return crow::response(200, res);
    });

    // ------------------------------------------------------------
    // POST /vendor/<merchant_id>/foods
    // (lives here rather than FoodController since it's identity-gated
    // by merchant_id just like the other vendor-only routes)
    // ------------------------------------------------------------
    CROW_ROUTE(app, "/vendor/<string>/foods").methods(crow::HTTPMethod::POST)
    ([&store](const crow::request& req, const std::string& merchantId) {
        auto vendor = store.findVendorByMerchantId(merchantId);
        if (!vendor) return crow::response(404, "{\"error\":\"Vendor not found\"}");

        auto body = crow::json::load(req.body);
        if (!body || !body.has("name") || !body.has("price_ghs")) {
            return crow::response(400, "{\"error\":\"name and price_ghs are required\"}");
        }

        std::string name = body["name"].s();
        std::string desc = body.has("description") ? std::string(body["description"].s()) : "";
        double price = body["price_ghs"].d();

        Food food = store.addFood(vendor->id, name, desc, price);

        crow::json::wvalue res;
        res["message"] = "Food item added";
        res["food_id"] = food.id;
        return crow::response(201, res);
    });
}

// ============================================================
// 5. MAIN
// ============================================================
int main() {
    crow::SimpleApp app;

    // Everything lives in RAM for this build — no database file, no SQL.
    // Store is just a set of std::vectors guarded by a mutex (see the
    // Store class above). That means all data resets every time the
    // server restarts — worth saying out loud in your presentation as
    // the trade-off you made.
    Store store;

    registerVendorRoutes(app, store);
    registerFoodRoutes(app, store);
    registerOrderRoutes(app, store);
    registerPaymentRoutes(app, store);

    // --------------------------------------------------------
    // Serve the frontend as a static file — one server, one port,
    // no separate frontend dev server needed for the demo. Both
    // the student site and the vendor portal now live in the same
    // app.html (a client-side toggle switches between them), so
    // both routes just serve that one file.
    // --------------------------------------------------------
    auto serveApp = []() {
        crow::response res;
        std::ifstream file("frontend/app.html");
        std::stringstream buf; buf << file.rdbuf();
        res.set_header("Content-Type", "text/html");
        res.body = buf.str();
        return res;
    };

    CROW_ROUTE(app, "/")(serveApp);
    CROW_ROUTE(app, "/vendor")(serveApp);

    std::cout << "GCTU Food Delivery server starting on http://localhost:18080\n";
    std::cout << "  Student site: http://localhost:18080/\n";
    std::cout << "  Vendor portal: http://localhost:18080/vendor\n";

    app.port(18080).multithreaded().run();
    return 0;
}
