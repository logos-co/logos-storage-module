#include "storage_module_plugin.h"

#include "NetworkPresets.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <thread>
#include <vector>

namespace fs = std::filesystem;
using json = nlohmann::json;

// Module package version, injected at build time from metadata.json.
#ifndef STORAGE_MODULE_VERSION
#define STORAGE_MODULE_VERSION "0.0.0-dev"
#endif

// The constructor builds the whole node, so it gets a longer budget.
static constexpr int CREATE_TIMEOUT_MS = 10000;
static constexpr int SYNC_TIMEOUT_MS = 1000;
// A manifest can come from the network, even over Mix.
static constexpr int FETCH_MANIFEST_TIMEOUT_MS = 30000;

// A chunk is arbitrary bytes and json::dump() demands valid UTF-8.
static std::string base64Encode(const char* data, size_t len) {
    static const char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const unsigned char b0 = static_cast<unsigned char>(data[i]);
        const unsigned char b1 = (i + 1 < len) ? static_cast<unsigned char>(data[i + 1]) : 0;
        const unsigned char b2 = (i + 2 < len) ? static_cast<unsigned char>(data[i + 2]) : 0;
        out += kTable[b0 >> 2];
        out += kTable[((b0 & 0x03) << 4) | (b1 >> 4)];
        out += (i + 1 < len) ? kTable[((b1 & 0x0F) << 2) | (b2 >> 6)] : '=';
        out += (i + 2 < len) ? kTable[b2 & 0x3F] : '=';
    }
    return out;
}

// A reply value belongs to the binding and dies with the callback, so copy it.
static std::string fromFfi(const char* s) { return s ? std::string(s) : std::string(); }

static std::string replyText(int ret, const char* const* reply, const char* errMsg) {
    if (ret == RET_OK) {
        return reply ? fromFfi(*reply) : std::string();
    }
    return fromFfi(errMsg);
}

struct AsyncCallbackBase {
    virtual void handleResponse(bool ok, const std::string& msg) = 0;
    virtual ~AsyncCallbackBase() = default;
};

// A non-zero wrapper return means this already ran and freed the context.
static void asyncReply(int ret, const char* const* reply, const char* errMsg, void* userData) {
    if (!userData) {
        return;
    }
    auto* base = static_cast<AsyncCallbackBase*>(userData);
    base->handleResponse(ret == RET_OK, replyText(ret, reply, errMsg));
    delete base;
}

struct SyncCtx {
    std::mutex mtx;
    std::condition_variable ready;
    int resultCode = -1;
    std::string resultMsg;
    bool received = false;
    // Set when the caller gives up first: the callback then owns the deletion.
    std::atomic<bool> abandoned{false};
    // Only init() reads this: the constructor delivers it by callback.
    StorageCtx* created = nullptr;

    SyncCtx() = default;
    SyncCtx(const SyncCtx&) = delete;
    SyncCtx& operator=(const SyncCtx&) = delete;
};

// Returns true when the caller timed out first, so this reply owns what it carries.
static bool signalSync(SyncCtx* ctx, int ret, const std::string& msg, StorageCtx* created) {
    bool abandoned;
    {
        std::unique_lock<std::mutex> lock(ctx->mtx);
        ctx->resultCode = ret;
        ctx->resultMsg = msg;
        ctx->created = created;
        ctx->received = true;
        ctx->ready.notify_all();
        // Read abandoned under the lock the timeout path also takes.
        abandoned = ctx->abandoned.load();
    }
    if (abandoned) {
        delete ctx;
    }
    return abandoned;
}

static void syncReply(int ret, const char* const* reply, const char* errMsg, void* userData) {
    if (!userData) {
        return;
    }
    auto* ctx = static_cast<SyncCtx*>(userData);
    signalSync(ctx, ret, replyText(ret, reply, errMsg), nullptr);
}

static void syncCreateReply(int ret, StorageCtx* created, const char* errMsg, void* userData) {
    if (!userData) {
        return;
    }
    auto* ctx = static_cast<SyncCtx*>(userData);

    if (signalSync(ctx, ret, replyText(ret, nullptr, errMsg), created) && created) {
        // init() gave up on the wait, so nothing else can reach this node.
        storage_ctx_destroy(created);
    }
}

static constexpr int64_t DEFAULT_CHUNK_SIZE = 65536;

struct SyncResult {
    bool ok = false;
    std::string message;
    StorageCtx* created = nullptr;
    // libstorage didn't reply in time: the call may still run.
    bool timedOut = false;
};

static SyncResult waitSync(SyncCtx* ctx, int timeoutMs) {
    SyncResult r;
    bool shouldDelete;
    {
        std::unique_lock<std::mutex> lock(ctx->mtx);
        ctx->ready.wait_for(lock, std::chrono::milliseconds(timeoutMs), [ctx] { return ctx->received; });
        r.ok = ctx->received && ctx->resultCode == RET_OK;
        r.message = ctx->resultMsg;
        r.created = ctx->created;
        r.timedOut = !ctx->received;
        shouldDelete = ctx->received;
        if (!shouldDelete) {
            ctx->abandoned.store(true);
        }
    }
    if (shouldDelete) {
        delete ctx;
    }
    return r;
}

static StdLogosResult replyResult(const SyncResult& r, json value) {
    if (!r.ok) {
        return {false, {}, r.message};
    }
    return {true, std::move(value), ""};
}

template <typename Dispatch> static SyncResult syncCall(StorageCtx* ctx, Dispatch dispatch, int timeoutMs) {
    if (!ctx) {
        return {false, "Storage context not initialized.", nullptr};
    }
    auto* sctx = new SyncCtx();
    dispatch(sctx);
    return waitSync(sctx, timeoutMs);
}

template <typename Fn> static SyncResult syncCallNoArg(StorageCtx* ctx, Fn fn, int timeoutMs) {
    return syncCall(ctx, [ctx, fn](SyncCtx* s) { fn(ctx, syncReply, s); }, timeoutMs);
}

template <typename Fn> static SyncResult syncCallStrArg(StorageCtx* ctx, Fn fn, const std::string& arg, int timeoutMs) {
    return syncCall(ctx, [ctx, fn, &arg](SyncCtx* s) { fn(ctx, arg.c_str(), syncReply, s); }, timeoutMs);
}

struct Progress {
    int64_t total = 0;
    int64_t done = 0;
    int64_t pending = 0;
    int lastPercent = -1;
    // Download only: deliver the bytes themselves instead of a byte count.
    bool asChunks = false;
};

// Returns 0 while still inside the percentage point reported last.
static int64_t stepProgress(Progress& p, int64_t bytes) {
    p.done += bytes;
    p.pending += bytes;
    if (p.total > 0) {
        int percent = static_cast<int>((p.done * 100LL) / p.total);
        if (percent <= p.lastPercent) {
            return 0;
        }
        p.lastPercent = percent;
    }
    int64_t batch = p.pending;
    p.pending = 0;
    return batch;
}

// Upload session IDs restart at zero on every node, so the owner is part of the key.
using TransferKey = std::pair<const StorageModuleImpl*, std::string>;

struct StepResult {
    bool tracked = false;
    bool asChunks = false;
    int64_t batch = 0;
    int64_t total = 0;
};

// The event thread and the dispatch thread both touch a transfer, so the table owns the lock.
class TransferTable {
  public:
    void track(const TransferKey& key, const Progress& p) {
        std::lock_guard<std::mutex> lock(mtx);
        transfers[key] = p;
    }

    void forget(const TransferKey& key) {
        std::lock_guard<std::mutex> lock(mtx);
        transfers.erase(key);
    }

    void forgetOwner(const StorageModuleImpl* owner) {
        std::lock_guard<std::mutex> lock(mtx);
        for (auto it = transfers.begin(); it != transfers.end();) {
            it = (it->first.first == owner) ? transfers.erase(it) : std::next(it);
        }
    }

    StepResult advance(const TransferKey& key, int64_t bytes) {
        std::lock_guard<std::mutex> lock(mtx);
        auto it = transfers.find(key);
        if (it == transfers.end()) {
            return {};
        }

        StepResult step;
        step.tracked = true;
        step.asChunks = it->second.asChunks;
        step.total = it->second.total;
        if (!step.asChunks) {
            step.batch = stepProgress(it->second, bytes);
        }
        return step;
    }

    // The reply can overtake the last progress events, so the remainder up to the total goes out with it.
    StepResult finish(const TransferKey& key) {
        std::lock_guard<std::mutex> lock(mtx);
        auto it = transfers.find(key);
        if (it == transfers.end()) {
            return {};
        }

        const Progress& p = it->second;
        StepResult step;
        step.tracked = true;
        step.total = p.total;
        step.batch = std::max(p.total, p.done) - (p.done - p.pending);
        transfers.erase(it);
        return step;
    }

  private:
    std::mutex mtx;
    std::map<TransferKey, Progress> transfers;
};

static TransferTable uploads;
static TransferTable downloads;

using StorageEvent = void (StorageModuleImpl::*)(const std::string&);

// An uncaught exception inside a libstorage callback is fatal.
static void emitJsonEvent(StorageModuleImpl* impl, StorageEvent emit, const json& payload, const char* caller) {
    std::string data;
    try {
        data = payload.dump();
    } catch (const std::exception& e) {
        fprintf(stderr, "%s: failed to serialize event payload: %s\n", caller, e.what());
        return;
    } catch (...) {
        fprintf(stderr, "%s: failed to serialize event payload (unknown error)\n", caller);
        return;
    }
    (impl->*emit)(data);
}

static void emitBasicResponse(StorageModuleImpl* impl, StorageEvent emit, bool ok, const std::string& message,
                              const char* caller) {
    json j;
    j["success"] = ok;
    j["message"] = message;
    emitJsonEvent(impl, emit, j, caller);
}

// `total` is fileSize on upload, the manifest's datasetSize on download.
static void emitSessionProgress(StorageModuleImpl* impl, StorageEvent emit, const std::string& sessionId, int64_t bytes,
                                int64_t total, const char* caller) {
    json j;
    j["success"] = true;
    j["sessionId"] = sessionId;
    j["bytes"] = bytes;
    j["total"] = total;
    emitJsonEvent(impl, emit, j, caller);
}

static void emitSessionResult(StorageModuleImpl* impl, StorageEvent emit, bool ok, const std::string& sessionId,
                              const std::string& message, const std::string& okField, const char* caller) {
    json j;
    j["success"] = ok;
    j["sessionId"] = sessionId;
    if (ok && !okField.empty()) {
        j[okField] = message;
    } else if (!ok) {
        j["error"] = message;
    }
    emitJsonEvent(impl, emit, j, caller);
}

// Only the manifest carries the total size, and 0 means unknown.
static int64_t manifestDatasetSize(StorageCtx* ctx, const std::string& cid, bool isPrivate, bool advertise) {
    auto r = syncCall(
        ctx,
        [ctx, &cid, isPrivate, advertise](SyncCtx* s) {
            storage_ctx_download_manifest(ctx, cid.c_str(), isPrivate, advertise, syncReply, s);
        },
        FETCH_MANIFEST_TIMEOUT_MS);
    if (!r.ok) {
        fprintf(stderr, "manifestDatasetSize: failed to get the manifest for %s: %s\n", cid.c_str(), r.message.c_str());
        return 0;
    }

    try {
        json manifest = json::parse(r.message);
        if (!manifest.contains("datasetSize") || manifest["datasetSize"].is_null()) {
            return 0;
        }

        const auto& size = manifest["datasetSize"];
        int64_t bytes = 0;
        if (size.is_number_integer()) {
            bytes = size.get<int64_t>();
        } else if (size.is_string()) {
            bytes = std::stoll(size.get_ref<const std::string&>());
        }
        // A peer wrote this manifest, so a negative size is a thing that happens.
        return bytes > 0 ? bytes : 0;
    } catch (const std::exception& e) {
        fprintf(stderr, "manifestDatasetSize: failed to parse the manifest for %s: %s\n", cid.c_str(), e.what());
    }
    return 0;
}

static void onUploadProgressEvent(const OnUploadProgressPayload* evt, void* userData) {
    if (!evt || !userData) {
        return;
    }
    auto* impl = static_cast<StorageModuleImpl*>(userData);
    std::string sessionId = fromFfi(evt->sessionId);

    StepResult step = uploads.advance({impl, sessionId}, static_cast<int64_t>(evt->storedBytes));
    if (step.batch == 0) {
        return;
    }

    emitSessionProgress(impl, &StorageModuleImpl::storageUploadProgress, sessionId, step.batch, step.total,
                        "onUploadProgressEvent");
}

static void onDownloadChunkEvent(const OnDownloadChunkPayload* evt, void* userData) {
    if (!evt || !userData) {
        return;
    }
    auto* impl = static_cast<StorageModuleImpl*>(userData);
    std::string cid = fromFfi(evt->cid);

    StepResult step = downloads.advance({impl, cid}, static_cast<int64_t>(evt->data.len));
    if (!step.tracked) {
        return;
    }

    if (step.asChunks) {
        json j;
        j["success"] = true;
        j["sessionId"] = cid;
        j["chunk"] = base64Encode(reinterpret_cast<const char*>(evt->data.data), evt->data.len);
        emitJsonEvent(impl, &StorageModuleImpl::storageDownloadProgress, j, "onDownloadChunkEvent");
        return;
    }

    if (step.batch == 0) {
        return;
    }
    emitSessionProgress(impl, &StorageModuleImpl::storageDownloadProgress, cid, step.batch, step.total,
                        "onDownloadChunkEvent");
}

static void onDownloadDoneEvent(const OnDownloadDonePayload* evt, void* userData) {
    if (!evt || !userData) {
        return;
    }
    auto* impl = static_cast<StorageModuleImpl*>(userData);
    std::string cid = fromFfi(evt->cid);
    std::string error = fromFfi(evt->error);

    downloads.forget({impl, cid});
    emitSessionResult(impl, &StorageModuleImpl::storageDownloadDone, error.empty(), cid, error, "",
                      "onDownloadDoneEvent");
}

// The reply can overtake the last chunks, so only on_download_done ends a stream.
static void ignoreStreamReply(int, const char* const*, const char*, void*) {}

// A listener registration answers with its id, and zero means it failed.
static bool registerTransferListeners(StorageCtx* ctx, StorageModuleImpl* impl) {
    if (storage_ctx_add_on_upload_progress_listener(ctx, onUploadProgressEvent, impl) == 0) {
        return false;
    }

    if (storage_ctx_add_on_download_chunk_listener(ctx, onDownloadChunkEvent, impl) == 0) {
        return false;
    }

    return storage_ctx_add_on_download_done_listener(ctx, onDownloadDoneEvent, impl) != 0;
}

struct SimpleEventCtx : AsyncCallbackBase {
    StorageModuleImpl* impl;
    StorageEvent event;

    SimpleEventCtx(StorageModuleImpl* i, StorageEvent ev) : impl(i), event(ev) {}

    void handleResponse(bool ok, const std::string& msg) override {
        emitBasicResponse(impl, event, ok, msg, "SimpleEventCtx");
    }
};

enum class NodeCommand { Start, Stop };

// Moves the node's running flag when the command lands, then emits like SimpleEventCtx.
struct RunningEventCtx : AsyncCallbackBase {
    StorageModuleImpl* impl;
    StorageEvent event;
    NodeCommand command;
    std::atomic<bool>* running;
    std::atomic<bool>* busy;

    RunningEventCtx(StorageModuleImpl* i, StorageEvent ev, NodeCommand c, std::atomic<bool>* r, std::atomic<bool>* b)
        : impl(i), event(ev), command(c), running(r), busy(b) {}

    void handleResponse(bool ok, const std::string& msg) override {
        if (ok) {
            running->store(command == NodeCommand::Start);
        }

        busy->store(false);

        emitBasicResponse(impl, event, ok, msg, "RunningEventCtx");
    }
};

struct UploadFileCtx : AsyncCallbackBase {
    StorageModuleImpl* impl;
    std::string sessionId;

    UploadFileCtx(StorageModuleImpl* i, std::string sid) : impl(i), sessionId(std::move(sid)) {}

    void handleResponse(bool ok, const std::string& msg) override {
        StepResult rest = uploads.finish({impl, sessionId});
        if (ok && rest.batch > 0) {
            emitSessionProgress(impl, &StorageModuleImpl::storageUploadProgress, sessionId, rest.batch, rest.total,
                                "UploadFileCtx");
        }
        emitSessionResult(impl, &StorageModuleImpl::storageUploadDone, ok, sessionId, msg, "cid", "UploadFileCtx");
    }
};

// A failed chunk leaves the session usable, so the caller decides what next.
struct UploadChunkCtx : AsyncCallbackBase {
    StorageModuleImpl* impl;
    std::string sessionId;
    int64_t bytes;

    UploadChunkCtx(StorageModuleImpl* i, std::string sid, int64_t n) : impl(i), sessionId(std::move(sid)), bytes(n) {}

    void handleResponse(bool ok, const std::string& msg) override {
        json j;
        j["success"] = ok;
        j["sessionId"] = sessionId;
        if (ok) {
            j["bytes"] = bytes;
        } else {
            j["error"] = msg;
        }
        emitJsonEvent(impl, &StorageModuleImpl::storageUploadProgress, j, "UploadChunkCtx");
    }
};

struct FetchManifestCtx : AsyncCallbackBase {
    StorageModuleImpl* impl;
    std::string cid;

    FetchManifestCtx(StorageModuleImpl* i, std::string c) : impl(i), cid(std::move(c)) {}

    void handleResponse(bool ok, const std::string& msg) override {
        json j;
        j["cid"] = cid;
        if (ok) {
            try {
                j["manifest"] = json::parse(msg);
                j["success"] = true;
            } catch (...) {
                j["success"] = false;
                j["error"] = "Failed to parse manifest.";
            }
        } else {
            j["success"] = false;
            j["error"] = msg;
        }
        emitJsonEvent(impl, &StorageModuleImpl::storageDownloadManifestDone, j, "FetchManifestCtx");
    }
};

// Handles a background content removal.  Removing a large dataset can take a
// long time so it uses async callbacks to avoid blocking.
//
// On completion emits "storageRemoveDone".
// JSON payload on success:  {success:true,  cid}
// JSON payload on failure:  {success:false, cid, error}
struct RemoveCtx : AsyncCallbackBase {
    StorageModuleImpl* impl;
    std::string cid;

    RemoveCtx(StorageModuleImpl* i, std::string c) : impl(i), cid(std::move(c)) {}

    void handleResponse(bool ok, const std::string& msg) override {
        json j;
        j["cid"] = cid;
        j["success"] = ok;
        if (!ok) {
            j["error"] = msg;
        }
        emitJsonEvent(impl, &StorageModuleImpl::storageRemoveDone, j, "RemoveCtx");
    }
};

// Handles a name call that asks the DHT peers.
// It uses async callbacks to avoid blocking while looking into DHT.
//
// JSON payload on success:  {success:true,  <arguments>, <okField>}
// JSON payload on failure:  {success:false, <arguments>, error}
struct NameCtx : AsyncCallbackBase {
    StorageModuleImpl* impl;
    StorageEvent emit;
    json payload;
    std::string okField;

    NameCtx(StorageModuleImpl* i, StorageEvent e, json p, std::string f)
        : impl(i), emit(e), payload(std::move(p)), okField(std::move(f)) {}

    void handleResponse(bool ok, const std::string& msg) override {
        payload["success"] = ok;
        if (ok && !okField.empty()) {
            payload[okField] = msg;
        } else if (!ok) {
            payload["error"] = msg;
        }
        emitJsonEvent(impl, emit, payload, "NameCtx");
    }
};

StorageModuleImpl::StorageModuleImpl() : storageCtx(nullptr) {
    fprintf(stderr, "StorageModuleImpl: Initializing...\n");
}

StorageModuleImpl::~StorageModuleImpl() {
    if (unloadThread.joinable()) {
        unloadThread.join();
    }

    if (storageCtx) {
        fprintf(stderr, "StorageModuleImpl: Warning - storage context was not "
                        "destroyed before plugin destruction\n");
        storageCtx = nullptr;
    }
}

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------
constexpr int configVersion = 6;
constexpr const char* defaultNetwork = "logos.test";

namespace {

// Legacy bootstrap nodes used in old version.
// Those bootstrap should be replaced by network configuration.
const char* const legacyBootstrapNodes[] = {
    "spr:CiUIAhIhA-VlcoiRm02KyIzrcTP-ljFpzTljfBRRKTIvhMIwqBqWEgIDARpJCicAJQgCEiED5WVyiJGbTYrIjOtxM_6WMWnNOWN8FFEpMi-"
    "EwjCoGpYQs8n8wQYaCwoJBHTKubmRAnU6GgsKCQR0yrm5kQJ1OipHMEUCIQDwUNsfReB4ty7JFS5WVQ6n1fcko89qVAOfQEHixa03rgIgan2-"
    "uFNDT-r4s9TOkLe9YBkCbsRWYCHGGVJ25rLj0QE",
    "spr:CiUIAhIhApIj9p6zJDRbw2NoCo-"
    "tj98Y760YbppRiEpGIE1yGaMzEgIDARpJCicAJQgCEiECkiP2nrMkNFvDY2gKj62P3xjvrRhumlGISkYgTXIZozMQvcz8wQYaCwoJBAWhF3WRAnVEG"
    "gsKCQQFoRd1kQJ1RCpGMEQCIFZB84O_nzPNuViqEGRL1vJTjHBJ-i5ZDgFL5XZxm4HAAiB8rbLHkUdFfWdiOmlencYVn0noSMRHzn4lJYoShuVzlw",
    "spr:CiUIAhIhApqRgeWRPSXocTS9RFkQmwTZRG-"
    "Cdt7UR2N7POoz606ZEgIDARpJCicAJQgCEiECmpGB5ZE9JehxNL1EWRCbBNlEb4J23tRHY3s86jPrTpkQj8_"
    "8wQYaCwoJBAXfEfiRAnVOGgsKCQQF3xH4kQJ1TipGMEQCIGWJMsF57N1iIEQgTH7IrVOgEgv0J2P2v3jvQr5Cjy-RAiAy4aiZ8QtyDvCfl_K_"
    "w6SyZ9csFGkRNTpirq_M_QNgKw",
};

// Drop the bootstrap nodes this build no longer serves and keep the rest.
json withoutLegacyBootstrap(const json& bootstrap) {
    json kept = json::array();

    for (const auto& node : bootstrap) {
        if (!node.is_string()) {
            // Should not happen: bootstrap nodes should be strings.
            continue;
        }

        const std::string spr = node.get<std::string>();
        bool isLegacy = false;

        for (const char* legacy : legacyBootstrapNodes) {
            if (spr == legacy) {
                isLegacy = true;
                break;
            }
        }

        if (!isLegacy) {
            kept.push_back(node);
        }
    }

    return kept;
}

// Throws when the network is unknown.
json networkPreset(const std::string& network) {
    const json presets = json::parse(NETWORK_PRESETS_JSON);

    if (!presets.contains(network)) {
        throw std::runtime_error("unknown network: " + network);
    }

    return presets.at(network);
}

// After NAT Traversal, nat options were reduced to "auto" or "extip:<address>"
bool isLegacyNat(const json& nat) {
    if (!nat.is_string()) {
        return true;
    }

    const std::string value = nat.get<std::string>();
    return value != "auto" && value.rfind("extip:", 0) != 0;
}

// A node with its own bootstrap nodes, or with none, is not on a preset network.
bool hasCustomBootstrap(const json& obj) {
    if (obj.value("no-bootstrap-node", false)) {
        return true;
    }

    return obj.contains("bootstrap-node") && !obj["bootstrap-node"].empty();
}

json migrateV0toV1(json obj) {
    if (!obj.contains("bootstrap-node") || !obj["bootstrap-node"].is_array()) {
        return obj;
    }

    const json kept = withoutLegacyBootstrap(obj["bootstrap-node"]);

    if (kept.empty()) {
        obj.erase("bootstrap-node");
    } else {
        obj["bootstrap-node"] = kept;
    }

    return obj;
}

json migrateV1toV2(json obj) {
    if (!obj.contains("mix-enabled")) {
        // Don't enable Mix by default on a custom bootstrap network.
        obj["mix-enabled"] = !hasCustomBootstrap(obj);
    }

    if (!obj.contains("nat-schedule-interval")) {
        // Shorter than libstorage's own default, for quicker NAT diagnostics.
        obj["nat-schedule-interval"] = "60s";
    }

    if (obj.contains("nat") && isLegacyNat(obj["nat"])) {
        obj.erase("nat");
    }

    return obj;
}

json migrateV2toV3(json obj) {
    // Discovery moved from discv5 to the libp2p DHT: there is no UDP port left.
    obj.erase("disc-port");

    return obj;
}

json migrateV3toV4(json obj) {
    if (!hasCustomBootstrap(obj)) {
        if (!obj.contains("network")) {
            obj["network"] = defaultNetwork;
        }

        // Delete the bootstrap nodes and the Mix config of a network:
        // init() takes the bootstrap nodes from the preset and the node finds the Mix relays itself.
        obj.erase("bootstrap-node");
        obj.erase("dht-mix-proxy");
        obj.erase("mix-pool-json");
    }

    // no-bootstrap-node is gone: remove the network in order to not
    // set any bootstrap nodes.
    if (obj.value("no-bootstrap-node", false)) {
        obj.erase("network");
    }

    obj.erase("no-bootstrap-node");

    // codex.dev is no longer a preset network.
    if (obj.contains("network") && obj["network"] == "codex.dev") {
        obj.erase("network");
    }

    return obj;
}

// Old configuration file before version 5.
fs::path legacyConfigPath() {
    const char* home = std::getenv("HOME");
#ifdef _WIN32
    if (!home) {
        home = std::getenv("USERPROFILE");
    }
#endif
    if (!home || !*home) {
        return {};
    }

    return fs::path(home) / ".logos_storage" / "config.json";
}

json migrateV4toV5(json obj, const fs::path& persistencePath) {
    // lexically_normal removes the . and .. segments: a/./b/../c becomes a/c.
    const fs::path dir = persistencePath.lexically_normal();

    // The data themselves are moved by init().
    obj["data-dir"] = (dir / "data").string();
    obj["log-file"] = (dir / "storage.log").string();
    // The log goes to the log-file, not to the output of the host.
    obj["log-format"] = "none";

    return obj;
}

json migrateV5toV6(json obj) {
    // The node finds the Mix relays and the DHT proxies through service discovery.
    obj.erase("dht-mix-proxy");
    obj.erase("mix-pool-json");

    return obj;
}

// Retrieve the bootstrap nodes of the network,
// unless the user has provided a custom bootstrap list.
// The node finds the Mix relays and proxies through service discovery.
// Throws when the config contains a mistyped value or the network is unknown.
json translateNetwork(json obj) {
    if (obj.contains("mix-enabled") && !obj["mix-enabled"].is_boolean()) {
        throw std::runtime_error("mix-enabled must be a boolean");
    }

    if (!obj.contains("network")) {
        return obj;
    }

    const json preset = networkPreset(obj["network"].get<std::string>());

    if (!hasCustomBootstrap(obj)) {
        obj["bootstrap-node"] = preset.at("bootstrap-node");
    }

    obj.erase("network");

    return obj;
}

// Throws when there is no persistence directory.
json withDefaultDataDir(json config, const fs::path& persistencePath) {
    if (!config.contains("data-dir")) {
        // logos-storage-nim's own default differs per platform.
        if (persistencePath.empty()) {
            throw std::runtime_error("no data-dir and no persistence directory");
        }

        config["data-dir"] = (persistencePath.lexically_normal() / "data").string();
    }

    return config;
}

// A config created at the current version did not go through migrateV4toV5.
json withDefaultLog(json config, const fs::path& persistencePath) {
    // Without a persistence directory, the node logs to the output of the host.
    if (persistencePath.empty()) {
        return config;
    }

    if (!config.contains("log-file")) {
        config["log-file"] = (persistencePath.lexically_normal() / "storage.log").string();
    }

    if (!config.contains("log-format")) {
        // The log goes to the log-file, not to the output of the host.
        config["log-format"] = "none";
    }

    return config;
}

} // namespace

// Load the configuration saved on disk.
// If the migration 5 is done, the configuration will be in the persistence folder.
// Otherwise, it should be in `~/.logos_storage/config.json`.
json StorageModuleImpl::persistedConfig() {
    fs::path path = fs::path(instancePersistencePath()) / "config.json";

    std::error_code ec;
    bool exists = fs::exists(path, ec);

    if (ec) {
        throw std::runtime_error("cannot access " + path.string() + ": " + ec.message());
    }

    if (!exists && !legacyConfigPath().empty()) {
        // A version before 5 saved it in ~/.logos_storage.
        path = legacyConfigPath();
        exists = fs::exists(path, ec);

        if (ec) {
            throw std::runtime_error("cannot access " + path.string() + ": " + ec.message());
        }
    }

    if (!exists) {
        return json::object();
    }

    std::ifstream file(path);

    if (!file) {
        throw std::runtime_error("cannot read " + path.string());
    }

    return json::parse(file);
}

bool StorageModuleImpl::persistConfig(json config) {
    const std::string& persistencePath = instancePersistencePath();

    if (persistencePath.empty()) {
        fprintf(stderr, "StorageModuleImpl::init: config not persisted, no persistence directory\n");
        return false;
    }

    std::error_code ec;
    fs::create_directories(persistencePath, ec);

    const fs::path path = fs::path(persistencePath) / "config.json";
    std::ofstream file(path);

    file << config.dump();
    file.close();

    if (!file) {
        fprintf(stderr, "StorageModuleImpl::init: cannot write %s, config: %s\n", path.string().c_str(),
                config.dump().c_str());
        fs::remove(path, ec);
        return false;
    }

    return true;
}

json StorageModuleImpl::migrateConfigVersion() {
    json obj = persistedConfig();
    const int version = obj.value("config-version", 0);

    if (version >= configVersion) {
        return obj;
    }

    switch (version) {
    case 0:
        obj = migrateV0toV1(obj);
        [[fallthrough]];
    case 1:
        obj = migrateV1toV2(obj);
        [[fallthrough]];
    case 2:
        obj = migrateV2toV3(obj);
        [[fallthrough]];
    case 3:
        obj = migrateV3toV4(obj);
        [[fallthrough]];
    case 4:
        obj = migrateV4toV5(obj, instancePersistencePath());
        [[fallthrough]];
    case 5:
        obj = migrateV5toV6(obj);
    }

    obj["config-version"] = configVersion;

    return obj;
}

void StorageModuleImpl::maybeMoveOldData(const json& config) {
    if (instancePersistencePath().empty()) {
        return;
    }

    const json saved = persistedConfig();

    if (saved.value("config-version", 0) >= 5) {
        return;
    }

    const fs::path oldData = saved.value("data-dir", std::string());
    const fs::path data = config.value("data-dir", std::string());
    std::error_code ec;

    const bool hasOldData = fs::exists(oldData, ec);

    if (ec) {
        throw std::runtime_error("cannot access " + oldData.string() + ": " + ec.message());
    }

    if (!hasOldData) {
        return;
    }

    fs::rename(oldData, data, ec);

    if (ec) {
        // Windows does not replace an empty directory.
        std::error_code ignored;

        if (fs::is_empty(data, ignored) && fs::remove(data, ignored)) {
            fs::rename(oldData, data, ec);
        }
    }

    // A rename fails across filesystems: copy the data, then delete the old one.
    if (ec == std::errc::cross_device_link && !fs::exists(data)) {
        ec.clear();
        fs::copy(oldData, data, fs::copy_options::recursive, ec);

        if (ec) {
            // Delete the partial copy, so the next start can retry.
            std::error_code cleanup;
            fs::remove_all(data, cleanup);

            if (cleanup) {
                fprintf(stderr, "StorageModuleImpl::init: cannot remove the partial copy %s: %s\n",
                        data.string().c_str(), cleanup.message().c_str());
            }
        } else {
            fs::remove_all(oldData, ec);
        }
    }

    if (ec) {
        throw std::runtime_error("cannot move " + oldData.string() + " to " + data.string() + ": " + ec.message());
    }
}

StdLogosResult StorageModuleImpl::loadConfigOrDefault() {
    if (instancePersistencePath().empty()) {
        return {false, {}, "No persistence directory: the module is not loaded by a host."};
    }

    try {
        auto migrated = migrateConfigVersion();
        // Throws when the network is unknown.
        translateNetwork(migrated);

        migrated = withDefaultDataDir(migrated, instancePersistencePath());
        migrated = withDefaultLog(migrated, instancePersistencePath());

        return {true, migrated.dump(), ""};
    } catch (const std::exception& e) {
        return {false, {}, std::string("Invalid configuration: ") + e.what()};
    }
}

bool StorageModuleImpl::init(const std::string& cfg) {
    fprintf(stderr, "StorageModuleImpl::init called\n");

    if (storageCtx) {
        fprintf(stderr, "StorageModuleImpl::init: context already initialized\n");
        return false;
    }

    nodeConfigJson = cfg;
    json parsed;

    try {
        parsed = json::parse(cfg);
    } catch (const std::exception& e) {
        fprintf(stderr, "StorageModuleImpl::init: config left as-is, %s\n", e.what());
    }

    if (parsed.is_object()) {
        json storageConfig;

        try {
            parsed = withDefaultDataDir(parsed, instancePersistencePath());
            parsed = withDefaultLog(parsed, instancePersistencePath());
            storageConfig = translateNetwork(parsed);
        } catch (const std::exception& e) {
            fprintf(stderr, "StorageModuleImpl::init: invalid config, %s\n", e.what());
            return false;
        }

        try {
            maybeMoveOldData(parsed);
        } catch (const std::exception& e) {
            fprintf(stderr, "StorageModuleImpl::init: %s\n", e.what());
            return false;
        }

        if (!parsed.contains("config-version")) {
            parsed["config-version"] = configVersion;
        }

        storageConfig.erase("config-version");
        nodeConfigJson = storageConfig.dump();
    }

    auto* sctx = new SyncCtx();
    storage_ctx_create(nodeConfigJson.c_str(), syncCreateReply, sctx);
    SyncResult r = waitSync(sctx, CREATE_TIMEOUT_MS);

    if (!r.ok || !r.created) {
        fprintf(stderr, "StorageModuleImpl::init failed: %s\n", r.message.c_str());
        return false;
    }
    storageCtx = r.created;

    if (!registerTransferListeners(storageCtx, this)) {
        fprintf(stderr, "StorageModuleImpl::init: failed to register the "
                        "libstorage event listeners\n");
        storage_ctx_destroy(storageCtx);
        storageCtx = nullptr;
        return false;
    }

    networkName.clear();

    if (parsed.is_object()) {
        networkName = parsed.value("network", std::string());

        if (persistConfig(parsed)) {
            // The config a version before 5 saved is not read any more.
            std::error_code ec;
            const fs::path legacyHome = legacyConfigPath().parent_path();

            if (fs::exists(legacyHome, ec)) {
                fs::remove(legacyConfigPath(), ec);
                fs::remove(legacyHome, ec);
            }
        }
    }

    return true;
}

bool StorageModuleImpl::start() {
    fprintf(stderr, "StorageModuleImpl::start called\n");

    if (!storageCtx) {
        fprintf(stderr, "StorageModuleImpl::start: context not initialized\n");
        return false;
    }

    // Handle concurrent start requests.
    //
    // First call:
    //  - nodeBusy -> false
    //  - expected -> false
    //  - compare_exchange_strong returns true because nodeBusy switches to true
    //  - storage_ctx_start will be called
    //
    // Second call:
    //  - nodeBusy -> true
    //  - expected -> false
    //  - compare_exchange_strong returns false because nodeBusy is already true
    //  - storage_ctx_start will not be called
    //
    // Another way to look at it with 2 threads A and B:
    // A : start()
    // B : start()
    // A :   compare_exchange(false -> true)      -> success, true
    // B :   compare_exchange(false -> true)      -> fails, false
    // B :   return false
    // A :   nodeRunning.load() -> false
    // A :   storage_ctx_start(...)
    // A : callback response received
    // A :   nodeRunning = true, nodeBusy = false
    bool expected = false;
    if (!nodeBusy.compare_exchange_strong(expected, true)) {
        fprintf(stderr, "StorageModuleImpl::start: node is busy\n");
        return false;
    }

    if (nodeRunning.load()) {
        nodeBusy.store(false);
        emitBasicResponse(this, &StorageModuleImpl::storageStart, true, "", "StorageModuleImpl::start");
        return true;
    }

    auto* ctx =
        new RunningEventCtx(this, &StorageModuleImpl::storageStart, NodeCommand::Start, &nodeRunning, &nodeBusy);

    // On error the callback has already run: it cleared nodeBusy and freed ctx.
    if (storage_ctx_start(storageCtx, asyncReply, ctx) != RET_OK) {
        return false;
    }

    return true;
}

StdLogosResult StorageModuleImpl::stop() {
    fprintf(stderr, "StorageModuleImpl::stop called\n");

    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }

    bool expected = false;
    if (!nodeBusy.compare_exchange_strong(expected, true)) {
        return {false, {}, "Node is busy starting or stopping."};
    }

    auto* ctx = new RunningEventCtx(this, &StorageModuleImpl::storageStop, NodeCommand::Stop, &nodeRunning, &nodeBusy);

    // On error the callback has already run: it cleared nodeBusy and freed ctx.
    if (storage_ctx_stop(storageCtx, asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send stop command."};
    }

    return {true, {}, ""};
}

StdLogosResult StorageModuleImpl::destroy() {
    fprintf(stderr, "StorageModuleImpl::destroy called\n");

    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }

    bool expected = false;
    if (!nodeBusy.compare_exchange_strong(expected, true)) {
        return {false, {}, "Node is busy starting or stopping."};
    }

    return destroyContext();
}

// Expects the caller to hold nodeBusy, and releases it.
StdLogosResult StorageModuleImpl::destroyContext() {
    // The wrapper frees the context even when the teardown fails.
    int ret = storage_ctx_destroy(storageCtx);

    storageCtx = nullptr;
    uploads.forgetOwner(this);
    downloads.forgetOwner(this);
    nodeRunning.store(false);
    nodeBusy.store(false);

    if (ret != RET_OK) {
        return {false, {}, "Failed to destroy storage context."};
    }

    return {true, {}, ""};
}

LogosShutdown StorageModuleImpl::aboutToUnload() {
    fprintf(stderr, "StorageModuleImpl::aboutToUnload called\n");

    if (!storageCtx) {
        return LogosShutdown::Synchronous;
    }

    unloadThread = std::thread([this] {
        unload();
        unloadFinished();
    });

    return LogosShutdown::Asynchronous;
}

// Runs on the unload thread. The host waits up to 10 s for unloadFinished().
void StorageModuleImpl::unload() {
    // Separate budgets so a late nodeBusy release still leaves time to stop.
    const int busyTimeoutMs = 2000;
    const int stopTimeoutMs = 7000;

    int waitedMs = 0;

    bool expected = false;
    while (!nodeBusy.compare_exchange_strong(expected, true)) {
        // Past this the OS kills the process anyway.
        if (waitedMs >= busyTimeoutMs) {
            fprintf(stderr, "StorageModuleImpl::unload: node still busy, skipping destroy\n");
            return;
        }

        expected = false;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        waitedMs += 50;
    }

    if (nodeRunning.load()) {
        SyncResult r = syncCallNoArg(storageCtx, storage_ctx_stop, stopTimeoutMs);
        if (!r.ok) {
            fprintf(stderr, "StorageModuleImpl::unload: stop failed, skipping destroy: %s\n", r.message.c_str());
            return;
        }
    }

    StdLogosResult r = destroyContext();
    if (!r.success) {
        fprintf(stderr, "StorageModuleImpl::unload: %s\n", r.error.c_str());
    }
}

bool StorageModuleImpl::isRunning() { return nodeRunning.load(); }

StdLogosResult StorageModuleImpl::libstorageVersion() {
    // The buffer is thread-local and belongs to libstorage: copy, never free.
    const char* v = storage_version();
    if (!v) {
        return {false, {}, "Failed to get version."};
    }
    return {true, std::string(v), ""};
}

std::string StorageModuleImpl::moduleVersion() { return STORAGE_MODULE_VERSION; }

StdLogosResult StorageModuleImpl::dataDir() {
    auto r = syncCallNoArg(storageCtx, storage_ctx_repo, SYNC_TIMEOUT_MS);
    return replyResult(r, r.message);
}

StdLogosResult StorageModuleImpl::network() {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }

    return {true, networkName, ""};
}

StdLogosResult StorageModuleImpl::nodeConfig() {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }

    return {true, nodeConfigJson, ""};
}

StdLogosResult StorageModuleImpl::peerId() {
    auto r = syncCallNoArg(storageCtx, storage_ctx_peer_id, SYNC_TIMEOUT_MS);
    return replyResult(r, r.message);
}

StdLogosResult StorageModuleImpl::spr() {
    auto r = syncCallNoArg(storageCtx, storage_ctx_spr, SYNC_TIMEOUT_MS);
    return replyResult(r, r.message);
}

StdLogosResult StorageModuleImpl::debug() {
    auto r = syncCallNoArg(storageCtx, storage_ctx_debug, SYNC_TIMEOUT_MS);
    if (!r.ok) {
        return {false, {}, r.message};
    }
    try {
        return {true, json::parse(r.message), ""};
    } catch (...) {
        return {false, {}, "Failed to parse debug info."};
    }
}

LogosMap StorageModuleImpl::collectMetrics() {
    auto emptyMetrics = [] { return json{{"metrics", json::array()}}; };

    auto r = syncCallNoArg(storageCtx, storage_ctx_get_metrics, SYNC_TIMEOUT_MS);
    if (!r.ok) {
        return emptyMetrics();
    }
    try {
        json parsed = json::parse(r.message);
        if (!parsed.is_object()) {
            return emptyMetrics();
        }
        auto metrics = parsed.find("metrics");
        if (metrics == parsed.end() || !metrics->is_array()) {
            return emptyMetrics();
        }
        return parsed;
    } catch (...) {
        return emptyMetrics();
    }
}

StdLogosResult StorageModuleImpl::updateLogLevel(const std::string& logLevel) {
    auto r = syncCallStrArg(storageCtx, storage_ctx_log_level, logLevel, SYNC_TIMEOUT_MS);
    return replyResult(r, {});
}

StdLogosResult StorageModuleImpl::connect(const std::string& peerId, const std::vector<std::string>& peerAddresses) {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }

    // The wrapper encodes before it returns, so a borrowed view can be local.
    std::vector<const char*> addrs;
    addrs.reserve(peerAddresses.size());
    for (const auto& a : peerAddresses) {
        addrs.push_back(a.c_str());
    }
    StorageSeq_Str addrList{addrs.data(), addrs.size()};

    auto* ctx = new SimpleEventCtx(this, &StorageModuleImpl::storageConnect);
    if (storage_ctx_connect(storageCtx, peerId.c_str(), &addrList, asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send connect command."};
    }
    return {true, {}, ""};
}

StdLogosResult StorageModuleImpl::uploadInit(const std::string& filename, int64_t chunkSize, bool advertise) {
    auto r = syncCall(
        storageCtx,
        [this, &filename, chunkSize, advertise](SyncCtx* s) {
            storage_ctx_upload_init(storageCtx, filename.c_str(), static_cast<uint64_t>(chunkSize), advertise,
                                    syncReply, s);
        },
        SYNC_TIMEOUT_MS);
    return replyResult(r, r.message);
}

StdLogosResult StorageModuleImpl::uploadUrl(const std::string& filePath, int64_t chunkSize, bool advertise) {
    fprintf(stderr, "StorageModuleImpl::uploadUrl called with path=%s\n", filePath.c_str());
    if (!storageCtx || chunkSize <= 0) {
        return {false, {}, "Invalid arguments."};
    }

    std::error_code ec;
    if (!fs::exists(filePath, ec) || !fs::is_regular_file(filePath, ec)) {
        fprintf(stderr, "StorageModuleImpl::uploadUrl: file not found or not regular: %s\n", filePath.c_str());
        return {false, {}, "File not found: " + filePath};
    }

    // An unknown size disables the percentage throttling instead of poisoning it.
    int64_t fileSize = static_cast<int64_t>(fs::file_size(filePath, ec));
    if (ec) {
        fileSize = 0;
    }

    StdLogosResult ir = uploadInit(filePath, chunkSize, advertise);
    if (!ir.success) {
        return ir;
    }
    std::string sessionId = ir.value.get<std::string>();

    Progress p;
    p.total = fileSize;
    uploads.track({this, sessionId}, p);

    auto* ctx = new UploadFileCtx(this, sessionId);
    if (storage_ctx_upload_file(storageCtx, sessionId.c_str(), asyncReply, ctx) != RET_OK) {
        uploadCancel(sessionId);
        return {false, {}, "Failed to start file upload."};
    }
    return {true, sessionId, ""};
}

StdLogosResult StorageModuleImpl::uploadChunk(const std::string& sessionId, const std::string& chunk) {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }

    NimFfiBytes data;
    data.data = reinterpret_cast<uint8_t*>(const_cast<char*>(chunk.data()));
    data.len = chunk.size();

    auto* ctx = new UploadChunkCtx(this, sessionId, static_cast<int64_t>(chunk.size()));
    if (storage_ctx_upload_chunk(storageCtx, sessionId.c_str(), &data, asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send chunk."};
    }
    return {true, {}, ""};
}

StdLogosResult StorageModuleImpl::uploadFinalize(const std::string& sessionId) {
    auto r = syncCallStrArg(storageCtx, storage_ctx_upload_finalize, sessionId, SYNC_TIMEOUT_MS);
    return replyResult(r, r.message);
}

StdLogosResult StorageModuleImpl::uploadCancel(const std::string& sessionId) {
    auto r = syncCallStrArg(storageCtx, storage_ctx_upload_cancel, sessionId, SYNC_TIMEOUT_MS);
    uploads.forget({this, sessionId});
    return replyResult(r, {});
}

std::string StorageModuleImpl::downloadChunksInternal(const std::string& cid, const std::string& filepath, bool local,
                                                      int64_t chunkSize, bool isPrivate, bool advertise) {
    if (!storageCtx || chunkSize <= 0) {
        return {};
    }

    int64_t totalBytes = 0;
    if (!filepath.empty()) {
        totalBytes = manifestDatasetSize(storageCtx, cid, isPrivate, advertise);
        if (totalBytes == 0) {
            return {};
        }
    }

    auto r = syncCall(
        storageCtx,
        [this, &cid, chunkSize, local, isPrivate, advertise](SyncCtx* s) {
            storage_ctx_download_init(storageCtx, cid.c_str(), static_cast<uint64_t>(chunkSize), local, isPrivate,
                                      advertise, syncReply, s);
        },
        FETCH_MANIFEST_TIMEOUT_MS);
    if (!r.ok) {
        if (r.timedOut) {
            downloadCancel(cid);
        }
        return {};
    }

    Progress p;
    p.total = totalBytes;
    p.asChunks = filepath.empty();
    downloads.track({this, cid}, p);

    if (storage_ctx_download_stream(storageCtx, cid.c_str(), static_cast<uint64_t>(chunkSize), filepath.c_str(),
                                    ignoreStreamReply, nullptr) != RET_OK) {
        downloadCancel(cid);
        emitSessionResult(this, &StorageModuleImpl::storageDownloadDone, false, cid, "Failed to send download command.",
                          "", "downloadChunksInternal");
        return {};
    }
    return cid;
}

StdLogosResult StorageModuleImpl::downloadToUrl(const std::string& cid, const std::string& filePath, bool local,
                                                int64_t chunkSize, bool isPrivate, bool advertise) {
    std::string sessionId = downloadChunksInternal(cid, filePath, local, chunkSize, isPrivate, advertise);
    if (sessionId.empty()) {
        return {false, {}, "Failed to start download."};
    }
    return {true, sessionId, ""};
}

StdLogosResult StorageModuleImpl::downloadChunks(const std::string& cid, bool local, int64_t chunkSize, bool isPrivate,
                                                 bool advertise) {
    std::string sessionId = downloadChunksInternal(cid, "", local, chunkSize, isPrivate, advertise);
    if (sessionId.empty()) {
        return {false, {}, "Failed to start chunk download."};
    }
    return {true, sessionId, ""};
}

StdLogosResult StorageModuleImpl::downloadCancel(const std::string& sessionId) {
    auto r = syncCallStrArg(storageCtx, storage_ctx_download_cancel, sessionId, SYNC_TIMEOUT_MS);
    downloads.forget({this, sessionId});
    return replyResult(r, {});
}

StdLogosResult StorageModuleImpl::exists(const std::string& cid) {
    auto r = syncCallStrArg(storageCtx, storage_ctx_exists, cid, SYNC_TIMEOUT_MS);
    return replyResult(r, r.message == "true");
}

StdLogosResult StorageModuleImpl::fetch(const std::string& cid, bool isPrivate, bool advertise) {
    auto r = syncCall(
        storageCtx,
        [this, &cid, isPrivate, advertise](SyncCtx* s) {
            storage_ctx_fetch(storageCtx, cid.c_str(), isPrivate, advertise, syncReply, s);
        },
        FETCH_MANIFEST_TIMEOUT_MS);
    return replyResult(r, {});
}

StdLogosResult StorageModuleImpl::getAdvertise(const std::string& cid) {
    auto r = syncCallStrArg(storageCtx, storage_ctx_get_advertise, cid, SYNC_TIMEOUT_MS);
    return replyResult(r, r.message == "true");
}

StdLogosResult StorageModuleImpl::setAdvertise(const std::string& cid, bool advertise) {
    auto r = syncCall(
        storageCtx,
        [this, &cid, advertise](SyncCtx* s) {
            storage_ctx_set_advertise(storageCtx, cid.c_str(), advertise, syncReply, s);
        },
        SYNC_TIMEOUT_MS);
    return replyResult(r, {});
}

StdLogosResult StorageModuleImpl::namePublish(const std::string& label, const std::string& cid,
                                              std::optional<int64_t> seqnum) {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }
    if (seqnum && *seqnum < 0) {
        return {false, {}, "The seqnum can't be negative."};
    }
    auto* ctx =
        new NameCtx(this, &StorageModuleImpl::storageNamePublishDone, json{{"label", label}, {"cid", cid}}, "nameKey");
    // libstorage reads 0 as "no seqnum" and uses the current time.
    if (storage_ctx_name_publish(storageCtx, label.c_str(), cid.c_str(), static_cast<uint64_t>(seqnum.value_or(0)),
                                 asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send name publish command."};
    }
    return {true, {}, ""};
}

StdLogosResult StorageModuleImpl::nameStopPublishing(const std::string& label) {
    auto r = syncCallStrArg(storageCtx, storage_ctx_name_stop_publishing, label, SYNC_TIMEOUT_MS);
    return replyResult(r, {});
}

StdLogosResult StorageModuleImpl::nameList() {
    auto r = syncCallNoArg(storageCtx, storage_ctx_name_list, SYNC_TIMEOUT_MS);
    if (!r.ok) {
        return {false, {}, r.message};
    }
    try {
        json list = json::parse(r.message);
        if (!list.is_array()) {
            return {false, {}, "Failed to parse the name list."};
        }
        return {true, list, ""};
    } catch (...) {
        return {false, {}, "Failed to parse the name list."};
    }
}

StdLogosResult StorageModuleImpl::nameRefresh(const std::string& nameKey, const std::string& record) {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }
    auto* ctx = new NameCtx(this, &StorageModuleImpl::storageNameRefreshDone, json{{"nameKey", nameKey}}, "");
    if (storage_ctx_name_refresh(storageCtx, nameKey.c_str(), record.c_str(), asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send name refresh command."};
    }
    return {true, {}, ""};
}

StdLogosResult StorageModuleImpl::nameResolve(const std::string& nameKey) {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }
    auto* ctx = new NameCtx(this, &StorageModuleImpl::storageNameResolveDone, json{{"nameKey", nameKey}}, "cid");
    if (storage_ctx_name_resolve(storageCtx, nameKey.c_str(), asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send name resolve command."};
    }
    return {true, {}, ""};
}

StdLogosResult StorageModuleImpl::nameResolveKey(const std::string& peerId, const std::string& label) {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }
    auto* ctx = new NameCtx(this, &StorageModuleImpl::storageNameResolveKeyDone,
                            json{{"peerId", peerId}, {"label", label}}, "cid");
    if (storage_ctx_name_resolve_key(storageCtx, peerId.c_str(), label.c_str(), asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send name resolve key command."};
    }
    return {true, {}, ""};
}

StdLogosResult StorageModuleImpl::isNameKey(const std::string& key) {
    auto r = syncCallStrArg(storageCtx, storage_ctx_name_is_key, key, SYNC_TIMEOUT_MS);
    return replyResult(r, r.message == "true");
}

StdLogosResult StorageModuleImpl::remove(const std::string& cid) {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }
    auto* ctx = new RemoveCtx(this, cid);
    if (storage_ctx_delete(storageCtx, cid.c_str(), asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send remove command."};
    }
    return {true, {}, ""};
}

StdLogosResult StorageModuleImpl::space() {
    auto r = syncCallNoArg(storageCtx, storage_ctx_space, SYNC_TIMEOUT_MS);
    if (!r.ok) {
        return {false, {}, r.message};
    }
    try {
        return {true, json::parse(r.message), ""};
    } catch (...) {
        return {false, {}, "Failed to parse space info."};
    }
}

StdLogosResult StorageModuleImpl::manifests() {
    auto r = syncCallNoArg(storageCtx, storage_ctx_list, SYNC_TIMEOUT_MS);
    if (!r.ok) {
        return {false, {}, r.message};
    }
    try {
        json raw = json::parse(r.message);
        if (!raw.is_array()) {
            return {false, {}, "Failed to parse manifests."};
        }
        json list = json::array();
        for (const auto& item : raw) {
            json entry;
            if (item.contains("cid")) {
                entry["cid"] = item["cid"];
            }
            if (item.contains("manifest")) {
                const auto& m = item["manifest"];
                if (m.contains("treeCid")) {
                    entry["treeCid"] = m["treeCid"];
                }
                if (m.contains("datasetSize")) {
                    entry["datasetSize"] = m["datasetSize"];
                }
                if (m.contains("blockSize")) {
                    entry["blockSize"] = m["blockSize"];
                }
                if (m.contains("filename")) {
                    entry["filename"] = m["filename"];
                }
                if (m.contains("mimetype")) {
                    entry["mimetype"] = m["mimetype"];
                }
            }
            list.push_back(entry);
        }
        return {true, list, ""};
    } catch (...) {
        return {false, {}, "Failed to parse manifests."};
    }
}

StdLogosResult StorageModuleImpl::downloadManifest(const std::string& cid, bool isPrivate, bool advertise) {
    if (!storageCtx) {
        return {false, {}, "Storage context not initialized."};
    }
    auto* ctx = new FetchManifestCtx(this, cid);
    if (storage_ctx_download_manifest(storageCtx, cid.c_str(), isPrivate, advertise, asyncReply, ctx) != RET_OK) {
        return {false, {}, "Failed to send download manifest command."};
    }
    return {true, {}, ""};
}

void StorageModuleImpl::importFiles(const std::string& path) {
    fprintf(stderr, "StorageModuleImpl::importFiles from path=%s\n", path.c_str());
    std::error_code ec;
    if (!fs::is_directory(path, ec)) {
        fprintf(stderr, "StorageModuleImpl::importFiles: not a directory: %s\n", path.c_str());
        return;
    }
    for (const auto& entry : fs::directory_iterator(path, ec)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        std::string fp = entry.path().string();
        fprintf(stderr, "StorageModuleImpl::importFiles: uploading %s\n", fp.c_str());
        StdLogosResult result = uploadUrl(fp, DEFAULT_CHUNK_SIZE, true);
        if (!result.success) {
            fprintf(stderr,
                    "StorageModuleImpl::importFiles: failed to start upload "
                    "for %s\n",
                    fp.c_str());
        } else {
            std::string sid = result.value.is_string() ? result.value.get<std::string>() : std::string();
            fprintf(stderr,
                    "StorageModuleImpl::importFiles: upload started, "
                    "session=%s\n",
                    sid.c_str());
        }
    }
}
