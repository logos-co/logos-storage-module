// Unit tests for StorageModuleImpl.
// All libstorage C functions are mocked at link time via mock_libstorage.cpp.
// Async mocks invoke the callback immediately so the condvar is signalled
// before waitSync's first check.

#include "storage_module_plugin.h"
#include <logos_test.h>

#include "NetworkPresets.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <string>

#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
extern std::map<std::string, nlohmann::json> storageMockArgs;
using json = nlohmann::json;
namespace fs = std::filesystem;

extern "C" {
void mock_fire_upload_progress(const char* sessionId, int64_t storedBytes);
void mock_fire_download_chunk(const char* cid, const uint8_t* data, size_t len);
void mock_fire_download_done(const char* cid, const char* error);
void mock_hold_transfer_replies(bool hold);
void mock_release_transfer_reply(void);
void mock_release_create(int rc);
}

// Helper: create an impl with a mocked, successfully initialized storage context.
static StorageModuleImpl* createInitializedImpl(LogosTestContext& t) {
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    auto* impl = new StorageModuleImpl();
    LOGOS_ASSERT_TRUE(impl->init("{\"data-dir\":\"/tmp/test\"}"));
    return impl;
}

// Counts the unloadFinished() calls. Shared, so a late call never reaches a dead test frame.
struct UnloadWatch {
    std::mutex mtx;
    std::condition_variable done;
    int finished = 0;

    // Unload runs on its own thread: wait for its unloadFinished().
    bool waitFinished() {
        std::unique_lock<std::mutex> lock(mtx);
        return done.wait_for(lock, std::chrono::seconds(5), [this] { return finished > 0; });
    }
};

static std::shared_ptr<UnloadWatch> watchUnload(StorageModuleImpl* impl) {
    auto watch = std::make_shared<UnloadWatch>();
    impl->_logosCoreSetUnloadFinished_([watch] {
        std::lock_guard<std::mutex> lock(watch->mtx);
        ++watch->finished;
        watch->done.notify_all();
    });
    return watch;
}

// init

LOGOS_TEST(init_succeeds_when_storage_ctx_create_succeeds) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);

    StorageModuleImpl impl;
    LOGOS_ASSERT_TRUE(impl.init("{\"data-dir\":\"/tmp/test\"}"));
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_create"));
}

LOGOS_TEST(init_registers_the_transfer_listeners) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_add_on_upload_progress_listener"));
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_add_on_download_chunk_listener"));
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_add_on_download_done_listener"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(init_fails_when_storage_ctx_create_fails) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_ERR);

    StorageModuleImpl impl;
    LOGOS_ASSERT_FALSE(impl.init("{\"data-dir\":\"/tmp/test\"}"));
}

LOGOS_TEST(isRunning_is_false_before_the_node_starts) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_FALSE(impl->isRunning());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(start_on_a_running_node_is_accepted_and_reported) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    impl->start();
    LOGOS_ASSERT_TRUE(impl->start());
    LOGOS_ASSERT_TRUE(impl->isRunning());
    LOGOS_ASSERT_EQ(events.all("storageStart").size(), static_cast<size_t>(2));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(start_while_starting_is_refused) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    t.mockCFunction("storage_ctx_start_pending").returns(1);

    impl->start();

    LOGOS_ASSERT_FALSE(impl->start());
    delete impl;
}

LOGOS_TEST(isRunning_follows_the_start_and_the_stop) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    impl->start();
    LOGOS_ASSERT_TRUE(impl->isRunning());

    impl->stop();
    LOGOS_ASSERT_FALSE(impl->isRunning());

    impl->destroy();
    delete impl;
}

// version

LOGOS_TEST(libstorageVersion_returns_mocked_string) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_version").returns("1.2.3-test");
    StdLogosResult vr = impl->libstorageVersion();

    LOGOS_ASSERT_TRUE(vr.success);
    LOGOS_ASSERT_EQ(vr.value.get<std::string>(), std::string("1.2.3-test"));
    LOGOS_ASSERT(t.cFunctionCalled("storage_version"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(libstorageVersion_needs_no_context) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_version").returns("9.9.9-test");

    StorageModuleImpl impl;
    StdLogosResult vr = impl.libstorageVersion();

    LOGOS_ASSERT_TRUE(vr.success);
    LOGOS_ASSERT_EQ(vr.value.get<std::string>(), std::string("9.9.9-test"));
}

// The value is injected at build time from metadata.json; the fallback
// "0.0.0-dev" only survives when the build failed to pass the define, so
// asserting against it verifies the injection pipeline actually ran.
LOGOS_TEST(moduleVersion_is_injected_from_build) {
    StorageModuleImpl impl;
    std::string v = impl.moduleVersion();

    LOGOS_ASSERT_FALSE(v.empty());
    LOGOS_ASSERT(v != std::string("0.0.0-dev"));
}

// start / stop

LOGOS_TEST(start_returns_true_after_init) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->start());
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_start"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(start_returns_false_without_init) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    LOGOS_ASSERT_FALSE(impl.start());
}

LOGOS_TEST(stop_fails_without_init) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    LOGOS_ASSERT_FALSE(impl.stop().success);
}

LOGOS_TEST(stop_succeeds_after_init) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->stop().success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_stop"));

    impl->destroy();
    delete impl;
}

// destroy

LOGOS_TEST(destroy_without_init_returns_error) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    // destroy() must not touch the C API when there is no context
    LOGOS_ASSERT_FALSE(impl.destroy().success);
    LOGOS_ASSERT(!t.cFunctionCalled("storage_ctx_destroy"));
}

LOGOS_TEST(destroy_succeeds_after_init) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->destroy().success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_destroy"));

    delete impl;
}

LOGOS_TEST(failed_destroy_drops_the_freed_context) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_destroy").returns(RET_ERR);
    LOGOS_ASSERT_FALSE(impl->destroy().success);
    LOGOS_ASSERT_FALSE(impl->destroy().success);
    LOGOS_ASSERT_EQ(t.cFunctionCallCount("storage_ctx_destroy"), 1);

    delete impl;
}

// aboutToUnload

LOGOS_TEST(aboutToUnload_stops_a_running_node) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    auto watch = watchUnload(impl);

    impl->start();
    LOGOS_ASSERT(impl->_logosCoreAboutToUnload_() == LogosShutdown::Asynchronous);
    LOGOS_ASSERT_TRUE(watch->waitFinished());

    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_stop"));
    LOGOS_ASSERT_FALSE(impl->isRunning());

    delete impl;
}

LOGOS_TEST(aboutToUnload_destroys_the_context) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    auto watch = watchUnload(impl);

    LOGOS_ASSERT(impl->_logosCoreAboutToUnload_() == LogosShutdown::Asynchronous);
    LOGOS_ASSERT_TRUE(watch->waitFinished());

    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_destroy"));
    // The context is gone, so there is nothing left for destroy() to take.
    LOGOS_ASSERT_FALSE(impl->destroy().success);

    delete impl;
}

LOGOS_TEST(aboutToUnload_without_a_context_touches_nothing) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    impl._logosCoreAboutToUnload_();

    LOGOS_ASSERT(!t.cFunctionCalled("storage_ctx_destroy"));
}

// peerId / spr / dataDir

LOGOS_TEST(peerId_returns_mocked_value) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_peer_id").returns("QmTestPeerId123");
    StdLogosResult r = impl->peerId();

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_EQ(r.value.get<std::string>(), std::string("QmTestPeerId123"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(spr_returns_mocked_value) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_spr").returns("spr:ABCD1234");
    StdLogosResult r = impl->spr();

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_EQ(r.value.get<std::string>(), std::string("spr:ABCD1234"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(dataDir_returns_mocked_value) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_repo").returns("/tmp/test-data");
    StdLogosResult r = impl->dataDir();

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_EQ(r.value.get<std::string>(), std::string("/tmp/test-data"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(network_is_empty_without_network) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    StdLogosResult r = impl->network();

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_EQ(r.value.get<std::string>(), std::string(""));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(network_returns_failure_without_init) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    LOGOS_ASSERT_FALSE(impl.network().success);
}

LOGOS_TEST(peerId_returns_failure_without_init) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    LOGOS_ASSERT_FALSE(impl.peerId().success);
}

// debug

LOGOS_TEST(debug_returns_parsed_map) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_debug").returns(R"({"id":"QmNode","addrs":[],"spr":"spr:AAAA","table":{}})");
    StdLogosResult r = impl->debug();

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_TRUE(r.value.is_object());
    LOGOS_ASSERT_FALSE(r.value.empty());
    LOGOS_ASSERT_TRUE(r.value.contains("id"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(debug_fails_on_invalid_json) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_debug").returns("not json");
    StdLogosResult r = impl->debug();
    LOGOS_ASSERT_FALSE(r.success);

    impl->destroy();
    delete impl;
}

// collectMetrics

LOGOS_TEST(collectMetrics_returns_parsed_metrics) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_get_metrics")
        .returns(R"({"metrics":[{"name":"test_metric","type":"gauge","help":"Test metric","value":1.0,"labels":{}}]})");
    LogosMap r = impl->collectMetrics();

    LOGOS_ASSERT_TRUE(r.is_object());
    LOGOS_ASSERT_TRUE(r.contains("metrics"));
    LOGOS_ASSERT_TRUE(r["metrics"].is_array());
    LOGOS_ASSERT_EQ(static_cast<int>(r["metrics"].size()), 1);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_get_metrics"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(collectMetrics_returns_empty_metrics_on_libstorage_error) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_get_metrics").returns(RET_ERR);
    LogosMap r = impl->collectMetrics();

    LOGOS_ASSERT_TRUE(r.is_object());
    LOGOS_ASSERT_TRUE(r.contains("metrics"));
    LOGOS_ASSERT_TRUE(r["metrics"].is_array());
    LOGOS_ASSERT_TRUE(r["metrics"].empty());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(collectMetrics_returns_empty_metrics_on_invalid_json) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_get_metrics").returns("not json");
    LogosMap r = impl->collectMetrics();

    LOGOS_ASSERT_TRUE(r.is_object());
    LOGOS_ASSERT_TRUE(r.contains("metrics"));
    LOGOS_ASSERT_TRUE(r["metrics"].is_array());
    LOGOS_ASSERT_TRUE(r["metrics"].empty());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(collectMetrics_returns_empty_metrics_when_payload_is_array) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_get_metrics").returns(R"([])");
    LogosMap r = impl->collectMetrics();

    LOGOS_ASSERT_TRUE(r.is_object());
    LOGOS_ASSERT_TRUE(r.contains("metrics"));
    LOGOS_ASSERT_TRUE(r["metrics"].is_array());
    LOGOS_ASSERT_TRUE(r["metrics"].empty());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(collectMetrics_returns_empty_metrics_when_metrics_missing) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_get_metrics").returns(R"({"other":[]})");
    LogosMap r = impl->collectMetrics();

    LOGOS_ASSERT_TRUE(r.is_object());
    LOGOS_ASSERT_TRUE(r.contains("metrics"));
    LOGOS_ASSERT_TRUE(r["metrics"].is_array());
    LOGOS_ASSERT_TRUE(r["metrics"].empty());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(collectMetrics_returns_empty_metrics_when_metrics_is_not_array) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_get_metrics").returns(R"({"metrics":{}})");
    LogosMap r = impl->collectMetrics();

    LOGOS_ASSERT_TRUE(r.is_object());
    LOGOS_ASSERT_TRUE(r.contains("metrics"));
    LOGOS_ASSERT_TRUE(r["metrics"].is_array());
    LOGOS_ASSERT_TRUE(r["metrics"].empty());

    impl->destroy();
    delete impl;
}

// updateLogLevel

LOGOS_TEST(updateLogLevel_returns_true_on_success) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->updateLogLevel("DEBUG").success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_log_level"));

    impl->destroy();
    delete impl;
}

// exists

LOGOS_TEST(exists_returns_true_when_cid_found) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_exists").returns("true");
    StdLogosResult r = impl->exists("QmSomeCid");
    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_TRUE(r.value.get<bool>());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(exists_returns_false_when_cid_not_found) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_exists").returns("false");
    StdLogosResult r = impl->exists("QmMissingCid");
    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_FALSE(r.value.get<bool>());

    impl->destroy();
    delete impl;
}

// getAdvertise

LOGOS_TEST(getAdvertise_returns_false) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_get_advertise").returns("false");
    StdLogosResult r = impl->getAdvertise("QmSomeCid");
    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_FALSE(r.value.get<bool>());
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_get_advertise"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(getAdvertise_returns_true) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_get_advertise").returns("true");
    StdLogosResult r = impl->getAdvertise("QmSomeCid");
    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_TRUE(r.value.get<bool>());

    impl->destroy();
    delete impl;
}

// fetch / remove

LOGOS_TEST(fetch_calls_storage_fetch) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->fetch("QmSomeCid", false, true).success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_fetch"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(remove_dispatches_and_emits_event) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->remove("QmSomeCid").success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_delete"));
    LOGOS_ASSERT_TRUE(events.has("storageRemoveDone"));

    impl->destroy();
    delete impl;
}

// space

LOGOS_TEST(space_returns_parsed_map) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_space")
        .returns(R"({"totalBlocks":100,"quotaMaxBytes":1000,"quotaUsedBytes":50,"quotaReservedBytes":10})");
    StdLogosResult r = impl->space();

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_TRUE(r.value.is_object());
    LOGOS_ASSERT_FALSE(r.value.empty());
    LOGOS_ASSERT_TRUE(r.value.contains("totalBlocks"));
    LOGOS_ASSERT_TRUE(r.value.contains("quotaMaxBytes"));

    impl->destroy();
    delete impl;
}

// manifests

LOGOS_TEST(manifests_returns_parsed_list) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_list")
        .returns(
            R"([{"cid":"QmABC","manifest":{"treeCid":"QmTree","datasetSize":1024,"blockSize":64,"filename":"test.txt","mimetype":"text/plain"}}])");
    StdLogosResult r = impl->manifests();

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_TRUE(r.value.is_array());
    LOGOS_ASSERT_EQ(static_cast<int>(r.value.size()), 1);

    impl->destroy();
    delete impl;
}

// downloadManifest

LOGOS_TEST(downloadManifest_dispatches_and_emits_event) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_download_manifest")
        .returns(
            R"({"treeCid":"QmTree","datasetSize":2048,"blockSize":64,"filename":"data.bin","mimetype":"application/octet-stream"})");
    StdLogosResult r = impl->downloadManifest("QmSomeCid", false, true);

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_TRUE(events.has("storageDownloadManifestDone"));

    impl->destroy();
    delete impl;
}

// uploadInit / uploadFinalize / uploadCancel

LOGOS_TEST(uploadInit_returns_session_id) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_upload_init").returns("session-abc-123");
    StdLogosResult r = impl->uploadInit("test.txt", 65536, true);

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_EQ(r.value.get<std::string>(), std::string("session-abc-123"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(uploadFinalize_returns_cid) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_upload_finalize").returns("QmFinalCid");
    StdLogosResult r = impl->uploadFinalize("session-abc-123");

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_EQ(r.value.get<std::string>(), std::string("QmFinalCid"));
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_upload_finalize"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(uploadCancel_returns_true) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->uploadCancel("session-abc-123").success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_upload_cancel"));

    impl->destroy();
    delete impl;
}

// uploadUrl input validation

LOGOS_TEST(uploadUrl_fails_with_nonexistent_file) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    StdLogosResult r = impl->uploadUrl("/nonexistent/path/file.txt", 65536, true);
    LOGOS_ASSERT_FALSE(r.success);

    impl->destroy();
    delete impl;
}

LOGOS_TEST(uploadUrl_fails_with_zero_chunk_size) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    StdLogosResult r = impl->uploadUrl("/tmp/test.txt", 0, true);
    LOGOS_ASSERT_FALSE(r.success);

    impl->destroy();
    delete impl;
}

// downloadCancel

LOGOS_TEST(downloadCancel_returns_true) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->downloadCancel("QmSomeCid").success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_download_cancel"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(downloadToUrl_progress_reports_total_bytes) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_download_manifest").returns(R"({"datasetSize":2048})");

    mock_hold_transfer_replies(true);
    StdLogosResult result = impl->downloadToUrl("QmSomeCid", "/tmp/logos-storage-test.bin", false, 65536, false, true);
    LOGOS_ASSERT_TRUE(result.success);

    const uint8_t block[64] = {};
    mock_fire_download_chunk("QmSomeCid", block, sizeof(block));
    mock_release_transfer_reply();
    mock_hold_transfer_replies(false);

    auto progress = events.all("storageDownloadProgress");
    LOGOS_ASSERT_EQ(progress.size(), static_cast<size_t>(1));

    // The total expected is the manifest datasetSize.
    json payload = json::parse(progress[0].data);
    LOGOS_ASSERT_EQ(payload["total"].get<int>(), 2048);

    impl->destroy();
    delete impl;
}

LOGOS_TEST(downloadChunks_cancels_and_emits_done_when_stream_dispatch_fails) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_download_stream").returns(RET_ERR);
    LOGOS_ASSERT_FALSE(impl->downloadChunks("QmSomeCid", false, 65536, false, true).success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_download_cancel"));

    auto done = events.all("storageDownloadDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    LOGOS_ASSERT_FALSE(json::parse(done[0].data)["success"].get<bool>());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(downloadChunks_cancels_the_search_when_download_init_times_out) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_download_init_no_reply").returns(1);
    LOGOS_ASSERT_FALSE(impl->downloadChunks("QmSomeCid", false, 65536, false, true).success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_download_cancel"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(downloadChunks_does_not_cancel_when_download_init_replies_an_error) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_download_init_reply_err").returns(1);
    LOGOS_ASSERT_FALSE(impl->downloadChunks("QmSomeCid", false, 65536, false, true).success);
    LOGOS_ASSERT_FALSE(t.cFunctionCalled("storage_ctx_download_cancel"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(download_chunk_after_reply_is_delivered_before_done) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    mock_hold_transfer_replies(true);
    LOGOS_ASSERT_TRUE(impl->downloadChunks("QmSomeCid", false, 65536, false, true).success);
    mock_release_transfer_reply();
    mock_hold_transfer_replies(false);
    LOGOS_ASSERT_FALSE(events.has("storageDownloadDone"));

    const uint8_t payload[] = {'a', 'b', 'c'};
    mock_fire_download_chunk("QmSomeCid", payload, sizeof(payload));
    LOGOS_ASSERT_TRUE(events.has("storageDownloadProgress"));

    mock_fire_download_done("QmSomeCid", "");
    auto done = events.all("storageDownloadDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    json result = json::parse(done[0].data);
    LOGOS_ASSERT_TRUE(result["success"].get<bool>());
    LOGOS_ASSERT_EQ(result["sessionId"].get<std::string>(), std::string("QmSomeCid"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(download_done_reports_stream_error) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    mock_hold_transfer_replies(true);
    LOGOS_ASSERT_TRUE(impl->downloadChunks("QmSomeCid", false, 65536, false, true).success);
    mock_hold_transfer_replies(false);

    mock_fire_download_done("QmSomeCid", "stream failed");
    auto done = events.all("storageDownloadDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    json result = json::parse(done[0].data);
    LOGOS_ASSERT_FALSE(result["success"].get<bool>());
    LOGOS_ASSERT_EQ(result["error"].get<std::string>(), std::string("stream failed"));

    impl->destroy();
    delete impl;
}

// connect

LOGOS_TEST(connect_fails_without_init) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    LOGOS_ASSERT_FALSE(impl.connect("QmPeer", {"addr1"}).success);
}

LOGOS_TEST(connect_succeeds_after_init) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->connect("QmPeer", {"/ip4/127.0.0.1/tcp/1234"}).success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_connect"));

    impl->destroy();
    delete impl;
}

// names

LOGOS_TEST(namePublish_dispatches_and_emits_the_name_key) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_publish").returns("QmNameKey");
    LOGOS_ASSERT_TRUE(impl->namePublish("catalog", "QmSomeCid", 7).success);
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_publish"]["label"].get<std::string>(), std::string("catalog"));
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_publish"]["cid"].get<std::string>(), std::string("QmSomeCid"));
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_publish"]["seqnum"].get<int64_t>(), int64_t{7});

    auto done = events.all("storageNamePublishDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    json payload = json::parse(done[0].data);
    LOGOS_ASSERT_TRUE(payload["success"].get<bool>());
    LOGOS_ASSERT_EQ(payload["label"].get<std::string>(), std::string("catalog"));
    LOGOS_ASSERT_EQ(payload["cid"].get<std::string>(), std::string("QmSomeCid"));
    LOGOS_ASSERT_EQ(payload["nameKey"].get<std::string>(), std::string("QmNameKey"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(namePublish_passes_the_seqnum_unchanged) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    const int64_t seqnums[] = {0, 1, std::numeric_limits<int64_t>::max()};
    for (int64_t seqnum : seqnums) {
        LOGOS_ASSERT_TRUE(impl->namePublish("catalog", "QmSomeCid", seqnum).success);
        LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_publish"]["seqnum"].get<int64_t>(), seqnum);
    }

    impl->destroy();
    delete impl;
}

LOGOS_TEST(namePublish_refuses_a_negative_seqnum) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_FALSE(impl->namePublish("catalog", "QmSomeCid", -1).success);
    LOGOS_ASSERT_EQ(t.cFunctionCallCount("storage_ctx_name_publish"), 0);

    impl->destroy();
    delete impl;
}

LOGOS_TEST(namePublish_without_seqnum_passes_0) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->namePublish("catalog", "QmSomeCid", std::nullopt).success);
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_publish"]["seqnum"].get<int64_t>(), 0);

    impl->destroy();
    delete impl;
}

LOGOS_TEST(nameRefresh_dispatches_and_emits_the_name_key) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->nameRefresh("QmNameKey", "c2lnbmVk").success);
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_refresh"]["nameKey"].get<std::string>(),
                    std::string("QmNameKey"));
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_refresh"]["record"].get<std::string>(), std::string("c2lnbmVk"));

    auto done = events.all("storageNameRefreshDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    json payload = json::parse(done[0].data);
    LOGOS_ASSERT_TRUE(payload["success"].get<bool>());
    LOGOS_ASSERT_EQ(payload["nameKey"].get<std::string>(), std::string("QmNameKey"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(nameResolve_emits_the_cid) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_resolve").returns("QmSomeCid");
    LOGOS_ASSERT_TRUE(impl->nameResolve("QmNameKey").success);
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_resolve"]["nameKey"].get<std::string>(),
                    std::string("QmNameKey"));

    auto done = events.all("storageNameResolveDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    json payload = json::parse(done[0].data);
    LOGOS_ASSERT_TRUE(payload["success"].get<bool>());
    LOGOS_ASSERT_EQ(payload["nameKey"].get<std::string>(), std::string("QmNameKey"));
    LOGOS_ASSERT_EQ(payload["cid"].get<std::string>(), std::string("QmSomeCid"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(nameResolveKey_emits_the_cid) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_resolve_key").returns("QmSomeCid");
    LOGOS_ASSERT_TRUE(impl->nameResolveKey("QmPeer", "catalog").success);
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_resolve_key"]["peerId"].get<std::string>(),
                    std::string("QmPeer"));
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_resolve_key"]["label"].get<std::string>(),
                    std::string("catalog"));

    auto done = events.all("storageNameResolveKeyDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    json payload = json::parse(done[0].data);
    LOGOS_ASSERT_TRUE(payload["success"].get<bool>());
    LOGOS_ASSERT_EQ(payload["peerId"].get<std::string>(), std::string("QmPeer"));
    LOGOS_ASSERT_EQ(payload["label"].get<std::string>(), std::string("catalog"));
    LOGOS_ASSERT_EQ(payload["cid"].get<std::string>(), std::string("QmSomeCid"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(name_resolves_emit_an_empty_cid_without_a_name_record) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->nameResolve("QmNameKey").success);
    LOGOS_ASSERT_TRUE(impl->nameResolveKey("QmPeer", "catalog").success);

    auto byKey = events.all("storageNameResolveDone");
    LOGOS_ASSERT_EQ(byKey.size(), static_cast<size_t>(1));
    json byKeyPayload = json::parse(byKey[0].data);
    LOGOS_ASSERT_TRUE(byKeyPayload["success"].get<bool>());
    LOGOS_ASSERT_EQ(byKeyPayload["cid"].get<std::string>(), std::string(""));

    auto byPeer = events.all("storageNameResolveKeyDone");
    LOGOS_ASSERT_EQ(byPeer.size(), static_cast<size_t>(1));
    json byPeerPayload = json::parse(byPeer[0].data);
    LOGOS_ASSERT_TRUE(byPeerPayload["success"].get<bool>());
    LOGOS_ASSERT_EQ(byPeerPayload["cid"].get<std::string>(), std::string(""));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(nameStopPublishing_forwards_the_label) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->nameStopPublishing("catalog").success);
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_stop_publishing"]["label"].get<std::string>(),
                    std::string("catalog"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(nameStopPublishing_reports_the_libstorage_error) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_stop_publishing_reply_err").returns(1);
    StdLogosResult r = impl->nameStopPublishing("catalog");

    LOGOS_ASSERT_FALSE(r.success);
    LOGOS_ASSERT_EQ(r.error, std::string("libstorage error: mock failure"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(nameList_returns_the_published_names) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_list")
        .returns(R"([{"label":"catalog","cid":"QmSomeCid","nameKey":"QmNameKey"}])");
    StdLogosResult r = impl->nameList();

    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_TRUE(r.value.is_array());
    LOGOS_ASSERT_EQ(static_cast<int>(r.value.size()), 1);
    LOGOS_ASSERT_EQ(r.value[0]["label"].get<std::string>(), std::string("catalog"));
    LOGOS_ASSERT_EQ(r.value[0]["cid"].get<std::string>(), std::string("QmSomeCid"));
    LOGOS_ASSERT_EQ(r.value[0]["nameKey"].get<std::string>(), std::string("QmNameKey"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(nameList_reports_the_libstorage_error) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_list_reply_err").returns(1);
    StdLogosResult r = impl->nameList();

    LOGOS_ASSERT_FALSE(r.success);
    LOGOS_ASSERT_EQ(r.error, std::string("libstorage error: mock failure"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(isNameKey_forwards_the_key) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    impl->isNameKey("QmNameKey");
    LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_name_is_key"]["nameKey"].get<std::string>(), std::string("QmNameKey"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(isNameKey_returns_true_for_a_name_key) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_is_key").returns("true");
    StdLogosResult r = impl->isNameKey("QmNameKey");
    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_TRUE(r.value.get<bool>());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(isNameKey_returns_false_for_a_dataset_cid) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_is_key").returns("false");
    StdLogosResult r = impl->isNameKey("QmSomeCid");
    LOGOS_ASSERT_TRUE(r.success);
    LOGOS_ASSERT_FALSE(r.value.get<bool>());

    impl->destroy();
    delete impl;
}

LOGOS_TEST(isNameKey_reports_the_libstorage_error) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_name_is_key_reply_err").returns(1);
    StdLogosResult r = impl->isNameKey("QmNameKey");

    LOGOS_ASSERT_FALSE(r.success);
    LOGOS_ASSERT_EQ(r.error, std::string("libstorage error: mock failure"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(name_events_report_the_libstorage_error) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    const std::string libstorageError = "libstorage error: mock failure";

    t.mockCFunction("storage_ctx_name_publish_reply_err").returns(1);
    t.mockCFunction("storage_ctx_name_refresh_reply_err").returns(1);
    t.mockCFunction("storage_ctx_name_resolve_reply_err").returns(1);
    t.mockCFunction("storage_ctx_name_resolve_key_reply_err").returns(1);

    LOGOS_ASSERT_TRUE(impl->namePublish("catalog", "QmSomeCid", 1).success);
    LOGOS_ASSERT_TRUE(impl->nameRefresh("QmNameKey", "c2lnbmVk").success);
    LOGOS_ASSERT_TRUE(impl->nameResolve("QmNameKey").success);
    LOGOS_ASSERT_TRUE(impl->nameResolveKey("QmPeer", "catalog").success);

    auto published = events.all("storageNamePublishDone");
    LOGOS_ASSERT_EQ(published.size(), static_cast<size_t>(1));
    json publish = json::parse(published[0].data);
    LOGOS_ASSERT_FALSE(publish["success"].get<bool>());
    LOGOS_ASSERT_EQ(publish["error"].get<std::string>(), libstorageError);
    LOGOS_ASSERT_EQ(publish["label"].get<std::string>(), std::string("catalog"));
    LOGOS_ASSERT_EQ(publish["cid"].get<std::string>(), std::string("QmSomeCid"));

    auto refreshed = events.all("storageNameRefreshDone");
    LOGOS_ASSERT_EQ(refreshed.size(), static_cast<size_t>(1));
    json refresh = json::parse(refreshed[0].data);
    LOGOS_ASSERT_FALSE(refresh["success"].get<bool>());
    LOGOS_ASSERT_EQ(refresh["error"].get<std::string>(), libstorageError);
    LOGOS_ASSERT_EQ(refresh["nameKey"].get<std::string>(), std::string("QmNameKey"));

    auto resolved = events.all("storageNameResolveDone");
    LOGOS_ASSERT_EQ(resolved.size(), static_cast<size_t>(1));
    json resolve = json::parse(resolved[0].data);
    LOGOS_ASSERT_FALSE(resolve["success"].get<bool>());
    LOGOS_ASSERT_EQ(resolve["error"].get<std::string>(), libstorageError);
    LOGOS_ASSERT_EQ(resolve["nameKey"].get<std::string>(), std::string("QmNameKey"));

    auto resolvedByKey = events.all("storageNameResolveKeyDone");
    LOGOS_ASSERT_EQ(resolvedByKey.size(), static_cast<size_t>(1));
    json resolveKey = json::parse(resolvedByKey[0].data);
    LOGOS_ASSERT_FALSE(resolveKey["success"].get<bool>());
    LOGOS_ASSERT_EQ(resolveKey["error"].get<std::string>(), libstorageError);
    LOGOS_ASSERT_EQ(resolveKey["peerId"].get<std::string>(), std::string("QmPeer"));
    LOGOS_ASSERT_EQ(resolveKey["label"].get<std::string>(), std::string("catalog"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(name_calls_fail_without_init_and_emit_no_event) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    LOGOS_ASSERT_FALSE(impl.namePublish("catalog", "QmSomeCid", 1).success);
    LOGOS_ASSERT_FALSE(impl.nameStopPublishing("catalog").success);
    LOGOS_ASSERT_FALSE(impl.nameList().success);
    LOGOS_ASSERT_FALSE(impl.nameRefresh("QmNameKey", "c2lnbmVk").success);
    LOGOS_ASSERT_FALSE(impl.nameResolve("QmNameKey").success);
    LOGOS_ASSERT_FALSE(impl.nameResolveKey("QmPeer", "catalog").success);

    LOGOS_ASSERT_FALSE(events.has("storageNamePublishDone"));
    LOGOS_ASSERT_FALSE(events.has("storageNameRefreshDone"));
    LOGOS_ASSERT_FALSE(events.has("storageNameResolveDone"));
    LOGOS_ASSERT_FALSE(events.has("storageNameResolveKeyDone"));
}

// Event wiring — typed `logos_events:` methods are forwarded to
// logos_test::recordEvent by tests/storage_events_test.cpp, so tests observe
// them via EventCapture. Construct the capture before the impl so it outlives
// any background thread the impl's destructor joins.

LOGOS_TEST(start_emits_storageStart_event) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->start());
    LOGOS_ASSERT_TRUE(events.has("storageStart"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(stop_emits_storageStop_event) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    LOGOS_ASSERT_TRUE(impl->stop().success);
    LOGOS_ASSERT_TRUE(events.has("storageStop"));

    impl->destroy();
    delete impl;
}

// Points HOME at an empty directory, so ~/.logos_storage is the one the test writes.
struct TempHome {
    fs::path dir =
        fs::temp_directory_path() /
        ("logos-storage-home-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path storageHome = dir / ".logos_storage";
    std::string previous;
    bool hadPrevious = false;

    TempHome() {
        const char* home = std::getenv("HOME");
        hadPrevious = home != nullptr;
        previous = hadPrevious ? home : "";
        fs::create_directories(storageHome);
        setenv("HOME", dir.c_str(), 1);
    }

    ~TempHome() {
        if (hadPrevious) {
            setenv("HOME", previous.c_str(), 1);
        } else {
            unsetenv("HOME");
        }
        fs::remove_all(dir);
    }

    void writeConfig(const std::string& content) { std::ofstream(storageHome / "config.json") << content; }
};

// Gives the impl an empty persistence directory, so the persisted config is the one the test writes.
struct TempPersistence {
    fs::path dir =
        fs::temp_directory_path() /
        ("logos-storage-persistence-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

    explicit TempPersistence(StorageModuleImpl& impl) {
        fs::create_directories(dir);
        impl._logosCoreSetContext_("", "", dir.string());
    }

    ~TempPersistence() { fs::remove_all(dir); }

    void writeConfig(const std::string& content) { std::ofstream(dir / "config.json") << content; }

    json persistedConfig() {
        std::ifstream file(dir / "config.json");
        return json::parse(file);
    }
};

// Saves `saved` as the persisted config, then loads it back.
static json migrated(StorageModuleImpl& impl, const json& saved) {
    TempPersistence persistence(impl);
    persistence.writeConfig(saved.dump());

    const StdLogosResult r = impl.loadConfigOrDefault();

    if (!r.success || !r.value.is_string()) {
        // An empty object on failure, so the assertion that follows fails on the field
        // it was actually checking.
        return json::object();
    }

    return json::parse(r.value.get<std::string>());
}

// The config init() passed to libstorage.
static json libstorageConfig() {
    return json::parse(storageMockArgs["storage_ctx_create"]["config"].get<std::string>());
}

// The bootstrap nodes this module ships for `network`.
static json presetBootstrap(const std::string& network) {
    return json::parse(NETWORK_PRESETS_JSON).at(network).at("bootstrap-node");
}

LOGOS_TEST(loadConfigOrDefault_fills_an_absent_data_dir) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig(json::object().dump());

    const json out = json::parse(impl.loadConfigOrDefault().value.get<std::string>());

    LOGOS_ASSERT_EQ(out["data-dir"].get<std::string>(), (persistence.dir / "data").string());
}

LOGOS_TEST(loadConfigOrDefault_keeps_the_present_data_dir) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 5}, {"data-dir", "/somewhere/else"}});

    LOGOS_ASSERT_EQ(out["data-dir"].get<std::string>(), std::string("/somewhere/else"));
}

LOGOS_TEST(loadConfigOrDefault_stamps_the_schema_version) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    LOGOS_ASSERT_EQ(migrated(impl, json::object())["config-version"].get<int>(), 6);
}

LOGOS_TEST(loadConfigOrDefault_leaves_a_current_config_alone) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 5}, {"nat", "extip:1.2.3.4"}});

    LOGOS_ASSERT_EQ(out["nat"].get<std::string>(), std::string("extip:1.2.3.4"));
}

LOGOS_TEST(loadConfigOrDefault_drops_a_legacy_bootstrap_list) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(
        impl, json{{"bootstrap-node",
                    json::array({"spr:CiUIAhIhA-VlcoiRm02KyIzrcTP-"
                                 "ljFpzTljfBRRKTIvhMIwqBqWEgIDARpJCicAJQgCEiED5WVyiJGbTYrIjOtxM_6WMWnNOWN8FFEpMi-"
                                 "EwjCoGpYQs8n8wQYaCwoJBHTKubmRAnU6GgsKCQR0yrm5kQJ1OipHMEUCIQDwUNsfReB4ty7JFS5WVQ6n1fck"
                                 "o89qVAOfQEHixa03rgIgan2-uFNDT-r4s9TOkLe9YBkCbsRWYCHGGVJ25rLj0QE"})}});

    LOGOS_ASSERT_FALSE(out.contains("bootstrap-node"));
}

LOGOS_TEST(loadConfigOrDefault_drops_an_empty_bootstrap_list) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"bootstrap-node", json::array()}});

    LOGOS_ASSERT_FALSE(out.contains("bootstrap-node"));
}

LOGOS_TEST(loadConfigOrDefault_keeps_the_present_bootstrap_config_not_legacy) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"bootstrap-node", json::array({"spr:MINE"})}});

    LOGOS_ASSERT_TRUE(out.contains("bootstrap-node"));
    LOGOS_ASSERT_EQ(out["bootstrap-node"][0].get<std::string>(), std::string("spr:MINE"));
}

LOGOS_TEST(loadConfigOrDefault_drops_only_the_legacy_bootstrap_node) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(
        impl, json{{"bootstrap-node",
                    json::array({"spr:CiUIAhIhA-VlcoiRm02KyIzrcTP-"
                                 "ljFpzTljfBRRKTIvhMIwqBqWEgIDARpJCicAJQgCEiED5WVyiJGbTYrIjOtxM_6WMWnNOWN8FFEpMi-"
                                 "EwjCoGpYQs8n8wQYaCwoJBHTKubmRAnU6GgsKCQR0yrm5kQJ1OipHMEUCIQDwUNsfReB4ty7JFS5WVQ6n1fck"
                                 "o89qVAOfQEHixa03rgIgan2-uFNDT-r4s9TOkLe9YBkCbsRWYCHGGVJ25rLj0QE",
                                 "spr:MINE"})}});

    LOGOS_ASSERT_EQ(out["bootstrap-node"].size(), 1u);
    LOGOS_ASSERT_EQ(out["bootstrap-node"][0].get<std::string>(), std::string("spr:MINE"));
}

LOGOS_TEST(loadConfigOrDefault_turns_mix_on_when_the_mix_config_is_absent) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    LOGOS_ASSERT_TRUE(migrated(impl, json::object())["mix-enabled"].get<bool>());
}

LOGOS_TEST(loadConfigOrDefault_leaves_mix_off_on_a_private_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"bootstrap-node", json::array({"spr:MINE"})}});

    LOGOS_ASSERT_FALSE(out["mix-enabled"].get<bool>());
}

LOGOS_TEST(loadConfigOrDefault_leaves_mix_value_when_the_mix_config_is_present) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    LOGOS_ASSERT_FALSE(migrated(impl, json{{"mix-enabled", false}})["mix-enabled"].get<bool>());
}

LOGOS_TEST(loadConfigOrDefault_drops_an_invalid_nat_value) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"nat", "any"}});

    LOGOS_ASSERT_FALSE(out.contains("nat"));
}

LOGOS_TEST(loadConfigOrDefault_keeps_a_valid_nat) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    LOGOS_ASSERT_EQ(migrated(impl, json{{"nat", "auto"}})["nat"].get<std::string>(), std::string("auto"));
    LOGOS_ASSERT_EQ(migrated(impl, json{{"nat", "extip:1.2.3.4"}})["nat"].get<std::string>(),
                    std::string("extip:1.2.3.4"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_disc_port) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 2}, {"disc-port", 8090}});

    LOGOS_ASSERT_FALSE(out.contains("disc-port"));
}

LOGOS_TEST(loadConfigOrDefault_does_not_fill_the_mix_configuration_of_the_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"network", "logos.dev"}});

    LOGOS_ASSERT_FALSE(out.contains("dht-mix-proxy"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_saved_mix_proxies_of_a_preset_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 3}, {"dht-mix-proxy", json::array({"stale"})}});

    LOGOS_ASSERT_FALSE(out.contains("dht-mix-proxy"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_saved_mix_pool_of_a_preset_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 3}, {"mix-pool-json", "stale"}});

    LOGOS_ASSERT_FALSE(out.contains("mix-pool-json"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_saved_mix_proxies_of_a_v5_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 5},
                                         {"bootstrap-node", json::array({"spr:MINE"})},
                                         {"dht-mix-proxy", json::array({"theirs"})}});

    LOGOS_ASSERT_FALSE(out.contains("dht-mix-proxy"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_saved_mix_pool_json_of_a_v5_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(
        impl, json{{"config-version", 5}, {"bootstrap-node", json::array({"spr:MINE"})}, {"mix-pool-json", "theirs"}});

    LOGOS_ASSERT_FALSE(out.contains("mix-pool-json"));
}

LOGOS_TEST(loadConfigOrDefault_keeps_the_mix_pool_path_of_a_v5_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 5}, {"mix-pool", "/path/to/mix-pool.json"}});

    LOGOS_ASSERT_EQ(out["mix-pool"].get<std::string>(), std::string("/path/to/mix-pool.json"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_empty_bootstrap_list_of_a_preset_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 3}, {"bootstrap-node", json::array()}});

    LOGOS_ASSERT_FALSE(out.contains("bootstrap-node"));
}

LOGOS_TEST(loadConfigOrDefault_sets_the_default_network_when_absent) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json::object());

    LOGOS_ASSERT_EQ(out["network"].get<std::string>(), std::string("logos.test"));
}

LOGOS_TEST(loadConfigOrDefault_keeps_the_present_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"network", "logos.dev"}});

    LOGOS_ASSERT_EQ(out["network"].get<std::string>(), std::string("logos.dev"));
}

LOGOS_TEST(loadConfigOrDefault_sets_no_network_on_a_private_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"bootstrap-node", json::array({"spr:MINE"})}});

    LOGOS_ASSERT_FALSE(out.contains("network"));
}

LOGOS_TEST(loadConfigOrDefault_drops_no_bootstrap_node) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 3}, {"no-bootstrap-node", true}});

    LOGOS_ASSERT_FALSE(out.contains("no-bootstrap-node"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_network_of_a_node_without_bootstrap) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 3}, {"no-bootstrap-node", true}, {"network", "logos.dev"}});

    LOGOS_ASSERT_FALSE(out.contains("network"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_codex_dev_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 3}, {"network", "codex.dev"}});

    LOGOS_ASSERT_FALSE(out.contains("network"));
}

LOGOS_TEST(loadConfigOrDefault_leaves_mix_alone_when_mix_is_off) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 5}, {"mix-enabled", false}});

    LOGOS_ASSERT_FALSE(out.contains("dht-mix-proxy"));
}

LOGOS_TEST(loadConfigOrDefault_drops_the_mix_proxies_of_a_private_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out =
        migrated(impl, json{{"bootstrap-node", json::array({"spr:MINE"})}, {"dht-mix-proxy", json::array({"theirs"})}});

    LOGOS_ASSERT_FALSE(out.contains("dht-mix-proxy"));
}

LOGOS_TEST(loadConfigOrDefault_reports_an_unknown_network) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig(json{{"network", "logos.nowhere"}}.dump());

    StdLogosResult r = impl.loadConfigOrDefault();

    LOGOS_ASSERT_FALSE(r.success);
}

LOGOS_TEST(loadConfigOrDefault_produces_same_output_on_repeated_calls) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json once = migrated(impl, json{{"nat", "any"}});
    const json twice = migrated(impl, once);

    LOGOS_ASSERT_TRUE(once == twice);
}

LOGOS_TEST(loadConfigOrDefault_leaves_mix_off_without_bootstrap_nodes) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"no-bootstrap-node", true}});

    LOGOS_ASSERT_FALSE(out["mix-enabled"].get<bool>());
}

LOGOS_TEST(loadConfigOrDefault_leaves_mix_alone_without_bootstrap_nodes) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 6},
                                         {"mix-enabled", true},
                                         {"no-bootstrap-node", true},
                                         {"dht-mix-proxy", json::array({"theirs"})}});

    LOGOS_ASSERT_EQ(out["dht-mix-proxy"], json::array({"theirs"}));
}

LOGOS_TEST(loadConfigOrDefault_reports_a_mistyped_config_version) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig(json{{"config-version", "2"}}.dump());

    StdLogosResult r = impl.loadConfigOrDefault();

    LOGOS_ASSERT_FALSE(r.success);
}

LOGOS_TEST(loadConfigOrDefault_uses_the_defaults_when_there_is_no_persisted_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    const StdLogosResult r = impl.loadConfigOrDefault();
    const json out = json::parse(r.value.get<std::string>());

    LOGOS_ASSERT_EQ(out["data-dir"].get<std::string>(), (persistence.dir / "data").string());
}

LOGOS_TEST(loadConfigOrDefault_normalizes_the_persistence_directory) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    const fs::path withDot = persistence.dir.parent_path() / "." / persistence.dir.filename();
    impl._logosCoreSetContext_("", "", withDot.string());

    const json out = json::parse(impl.loadConfigOrDefault().value.get<std::string>());

    LOGOS_ASSERT_EQ(out["data-dir"].get<std::string>(), (persistence.dir / "data").string());
    LOGOS_ASSERT_EQ(out["log-file"].get<std::string>(), (persistence.dir / "storage.log").string());
}

LOGOS_TEST(loadConfigOrDefault_fails_without_a_persistence_directory) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    StdLogosResult r = impl.loadConfigOrDefault();

    LOGOS_ASSERT_FALSE(r.success);
}

LOGOS_TEST(loadConfigOrDefault_reports_an_invalid_persisted_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig("{ not json");

    StdLogosResult r = impl.loadConfigOrDefault();

    LOGOS_ASSERT_FALSE(r.success);
}

LOGOS_TEST(init_does_not_migrate_the_config) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"nat", "any"}}.dump()));

    LOGOS_ASSERT_EQ(persistence.persistedConfig()["nat"].get<std::string>(), std::string("any"));
}

LOGOS_TEST(init_leaves_an_absent_mix_enabled_absent) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}}.dump()));

    LOGOS_ASSERT_FALSE(persistence.persistedConfig().contains("mix-enabled"));
}

LOGOS_TEST(init_passes_no_mix_configuration_of_the_network) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(
        impl.init(json{{"data-dir", "/tmp/test"}, {"mix-enabled", true}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_FALSE(libstorageConfig().contains("dht-mix-proxy"));
    LOGOS_ASSERT_FALSE(libstorageConfig().contains("mix-pool-json"));
}

LOGOS_TEST(init_does_not_persist_the_mix_configuration_of_the_network) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(
        impl.init(json{{"data-dir", "/tmp/test"}, {"mix-enabled", true}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_FALSE(persistence.persistedConfig().contains("dht-mix-proxy"));
}

LOGOS_TEST(init_passes_no_mix_configuration_when_mix_is_off) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_FALSE(libstorageConfig().contains("dht-mix-proxy"));
}

LOGOS_TEST(init_keeps_a_custom_mix_configuration) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"},
                                     {"mix-enabled", true},
                                     {"bootstrap-node", json::array({"spr:MINE"})},
                                     {"dht-mix-proxy", json::array({"theirs"})}}
                                    .dump()));

    LOGOS_ASSERT_EQ(libstorageConfig()["dht-mix-proxy"], json::array({"theirs"}));
}

LOGOS_TEST(init_passes_the_bootstrap_nodes_of_the_network) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_TRUE(libstorageConfig()["bootstrap-node"] == presetBootstrap("logos.dev"));
}

LOGOS_TEST(init_passes_no_bootstrap_nodes_without_network) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}}.dump()));

    LOGOS_ASSERT_FALSE(libstorageConfig().contains("bootstrap-node"));
}

LOGOS_TEST(init_does_not_pass_the_network_to_libstorage) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_FALSE(libstorageConfig().contains("network"));
}

LOGOS_TEST(init_keeps_a_custom_bootstrap_list) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"bootstrap-node", json::array({"spr:MINE"})}}.dump()));

    LOGOS_ASSERT_EQ(libstorageConfig()["bootstrap-node"], json::array({"spr:MINE"}));
}

LOGOS_TEST(init_fails_on_an_unknown_network) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_FALSE(impl.init(json{{"data-dir", "/tmp/test"}, {"network", "logos.nowhere"}}.dump()));
}

LOGOS_TEST(init_does_not_persist_the_bootstrap_nodes_of_the_network) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_FALSE(persistence.persistedConfig().contains("bootstrap-node"));
}

LOGOS_TEST(init_persists_the_network) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_EQ(persistence.persistedConfig()["network"].get<std::string>(), std::string("logos.dev"));
}

LOGOS_TEST(network_returns_the_configured_network) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_EQ(impl.network().value.get<std::string>(), std::string("logos.dev"));
}

LOGOS_TEST(nodeConfig_returns_the_configuration_given_to_libstorage) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(
        impl.init(json{{"data-dir", "/tmp/test"}, {"mix-enabled", true}, {"network", "logos.dev"}}.dump()));

    LOGOS_ASSERT_TRUE(json::parse(impl.nodeConfig().value.get<std::string>()) == libstorageConfig());
}

LOGOS_TEST(nodeConfig_returns_failure_without_init) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    LOGOS_ASSERT_FALSE(impl.nodeConfig().success);
}

LOGOS_TEST(init_fills_an_absent_data_dir) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json::object().dump()));

    LOGOS_ASSERT_EQ(persistence.persistedConfig()["data-dir"].get<std::string>(), (persistence.dir / "data").string());
}

LOGOS_TEST(loadConfigOrDefault_fills_an_absent_log_file) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    const json out = json::parse(impl.loadConfigOrDefault().value.get<std::string>());

    LOGOS_ASSERT_EQ(out["log-file"].get<std::string>(), (persistence.dir / "storage.log").string());
}

LOGOS_TEST(loadConfigOrDefault_keeps_the_present_log_file) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 5}, {"log-file", "/tmp/test.log"}});

    LOGOS_ASSERT_EQ(out["log-file"].get<std::string>(), std::string("/tmp/test.log"));
}

LOGOS_TEST(loadConfigOrDefault_replaces_the_log_file_of_an_older_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig(json{{"log-file", "/tmp/test.log"}}.dump());

    const json out = json::parse(impl.loadConfigOrDefault().value.get<std::string>());

    LOGOS_ASSERT_EQ(out["log-file"].get<std::string>(), (persistence.dir / "storage.log").string());
}

LOGOS_TEST(loadConfigOrDefault_turns_off_an_absent_log_format) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    LOGOS_ASSERT_EQ(migrated(impl, json::object())["log-format"].get<std::string>(), std::string("none"));
}

LOGOS_TEST(loadConfigOrDefault_keeps_the_present_log_format) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 5}, {"log-format", "json"}});

    LOGOS_ASSERT_EQ(out["log-format"].get<std::string>(), std::string("json"));
}

LOGOS_TEST(loadConfigOrDefault_turns_off_the_log_format_of_an_older_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"log-format", "json"}});

    LOGOS_ASSERT_EQ(out["log-format"].get<std::string>(), std::string("none"));
}

LOGOS_TEST(loadConfigOrDefault_fills_the_log_file_of_a_current_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig(json{{"config-version", 6}}.dump());

    const json out = json::parse(impl.loadConfigOrDefault().value.get<std::string>());

    LOGOS_ASSERT_EQ(out["log-file"].get<std::string>(), (persistence.dir / "storage.log").string());
}

LOGOS_TEST(loadConfigOrDefault_turns_off_the_log_format_of_a_current_config) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;

    const json out = migrated(impl, json{{"config-version", 6}});

    LOGOS_ASSERT_EQ(out["log-format"].get<std::string>(), std::string("none"));
}

LOGOS_TEST(init_fills_an_absent_log_file) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"config-version", 6}, {"data-dir", "/tmp/test"}}.dump()));

    LOGOS_ASSERT_EQ(libstorageConfig()["log-file"].get<std::string>(), (persistence.dir / "storage.log").string());
}

LOGOS_TEST(init_keeps_the_present_log_file) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"log-file", "/tmp/test.log"}}.dump()));

    LOGOS_ASSERT_EQ(libstorageConfig()["log-file"].get<std::string>(), std::string("/tmp/test.log"));
}

LOGOS_TEST(init_turns_off_an_absent_log_format) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"config-version", 6}, {"data-dir", "/tmp/test"}}.dump()));

    LOGOS_ASSERT_EQ(libstorageConfig()["log-format"].get<std::string>(), std::string("none"));
}

LOGOS_TEST(init_keeps_the_present_log_format) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}, {"log-format", "json"}}.dump()));

    LOGOS_ASSERT_EQ(libstorageConfig()["log-format"].get<std::string>(), std::string("json"));
}

LOGOS_TEST(init_config_is_not_migrated_again_on_load) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json{{"data-dir", "/tmp/test"}}.dump()));

    const json loaded = json::parse(impl.loadConfigOrDefault().value.get<std::string>());
    LOGOS_ASSERT_FALSE(loaded.contains("mix-enabled"));
}

LOGOS_TEST(init_fails_on_a_mistyped_mix_enabled) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_FALSE(impl.init(json{{"data-dir", "/tmp/test"}, {"mix-enabled", "yes"}}.dump()));
}

LOGOS_TEST(init_persists_the_config_it_was_given) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    const std::string config = json{
        {"config-version", 3},
        {"data-dir", "/tmp/test"},
        {"log-file", "/tmp/test.log"},
        {"log-format", "json"}}.dump();
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(config));

    std::ifstream file(persistence.dir / "config.json");
    std::string persisted((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());

    LOGOS_ASSERT_EQ(persisted, config);
}

LOGOS_TEST(init_does_not_persist_a_config_that_is_not_json) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(""));

    LOGOS_ASSERT_FALSE(fs::exists(persistence.dir / "config.json"));
}

LOGOS_TEST(loadConfigOrDefault_reports_an_unreadable_persistence_directory) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig(json{{"config-version", 5}}.dump());
    fs::permissions(persistence.dir, fs::perms::none);

    StdLogosResult r = impl.loadConfigOrDefault();

    fs::permissions(persistence.dir, fs::perms::owner_all);
    LOGOS_ASSERT_FALSE(r.success);
}

LOGOS_TEST(loadConfigOrDefault_reads_the_config_of_the_legacy_home) {
    auto t = LogosTestContext("storage_module");
    TempHome home;
    home.writeConfig(json{{"nat", "extip:1.2.3.4"}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    const json loaded = json::parse(impl.loadConfigOrDefault().value.get<std::string>());

    LOGOS_ASSERT_EQ(loaded["nat"].get<std::string>(), std::string("extip:1.2.3.4"));
}

LOGOS_TEST(loadConfigOrDefault_does_not_save_the_migrated_config) {
    auto t = LogosTestContext("storage_module");
    TempHome home;
    home.writeConfig(json{{"nat", "extip:1.2.3.4"}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    impl.loadConfigOrDefault();

    LOGOS_ASSERT_FALSE(fs::exists(persistence.dir / "config.json"));
}

LOGOS_TEST(loadConfigOrDefault_does_not_move_the_legacy_data) {
    auto t = LogosTestContext("storage_module");
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    std::ofstream(home.storageHome / "data" / "block") << "content";
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    impl.loadConfigOrDefault();

    LOGOS_ASSERT_TRUE(fs::exists(home.storageHome / "data" / "block"));
}

LOGOS_TEST(init_removes_the_legacy_config_once_saved) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    home.writeConfig(json{{"nat", "extip:1.2.3.4"}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(impl.loadConfigOrDefault().value.get<std::string>()));

    LOGOS_ASSERT_FALSE(fs::exists(home.storageHome / "config.json"));
}

LOGOS_TEST(init_keeps_the_legacy_config_when_the_data_cannot_be_moved) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    // A directory that is not empty cannot be replaced.
    fs::create_directories(persistence.dir / "data");
    std::ofstream(persistence.dir / "data" / "block") << "content";

    impl.init(impl.loadConfigOrDefault().value.get<std::string>());

    LOGOS_ASSERT_TRUE(fs::exists(home.storageHome / "config.json"));
}

LOGOS_TEST(init_fails_when_the_legacy_data_cannot_be_checked) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.dir / "locked" / "data");
    home.writeConfig(json{{"data-dir", (home.dir / "locked" / "data").string()}}.dump());
    fs::permissions(home.dir / "locked", fs::perms::none);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    const bool initialised = impl.init(impl.loadConfigOrDefault().value.get<std::string>());

    fs::permissions(home.dir / "locked", fs::perms::owner_all);
    LOGOS_ASSERT_FALSE(initialised);
}

LOGOS_TEST(init_does_not_move_the_data_of_a_current_config) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.dir / "custom-data");
    std::ofstream(home.dir / "custom-data" / "block") << "content";
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig(json{{"config-version", 5}, {"data-dir", (home.dir / "custom-data").string()}}.dump());

    impl.init(json{{"data-dir", (persistence.dir / "data").string()}}.dump());

    LOGOS_ASSERT_TRUE(fs::exists(home.dir / "custom-data" / "block"));
}

LOGOS_TEST(init_keeps_the_legacy_data_when_the_data_dir_is_unchanged) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.dir / "custom-data");
    std::ofstream(home.dir / "custom-data" / "block") << "content";
    home.writeConfig(json{{"data-dir", (home.dir / "custom-data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    impl.init(json{{"data-dir", (home.dir / "custom-data").string()}}.dump());

    LOGOS_ASSERT_TRUE(fs::exists(home.dir / "custom-data" / "block"));
}

LOGOS_TEST(legacy_data_moves_to_the_persistence_directory) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    std::ofstream(home.storageHome / "data" / "block") << "content";
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(impl.loadConfigOrDefault().value.get<std::string>()));

    LOGOS_ASSERT_TRUE(fs::exists(persistence.dir / "data" / "block"));
}

LOGOS_TEST(legacy_v4_data_moves_to_the_persistence_directory) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    std::ofstream(home.storageHome / "data" / "block") << "content";
    home.writeConfig(json{{"config-version", 4}, {"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(impl.loadConfigOrDefault().value.get<std::string>()));

    LOGOS_ASSERT_TRUE(fs::exists(persistence.dir / "data" / "block"));
}

LOGOS_TEST(legacy_data_dir_follows_the_moved_data) {
    auto t = LogosTestContext("storage_module");
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    const json loaded = json::parse(impl.loadConfigOrDefault().value.get<std::string>());
    LOGOS_ASSERT_EQ(loaded["data-dir"].get<std::string>(), (persistence.dir / "data").string());
}

// init moves the data before it creates the node: a failed node must not lose them.
LOGOS_TEST(legacy_data_dir_follows_the_data_moved_by_a_failed_init) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_ERR);
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    std::ofstream(home.storageHome / "data" / "block") << "content";
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_FALSE(impl.init(impl.loadConfigOrDefault().value.get<std::string>()));

    const json loaded = json::parse(impl.loadConfigOrDefault().value.get<std::string>());
    LOGOS_ASSERT_EQ(loaded["data-dir"].get<std::string>(), (persistence.dir / "data").string());
    LOGOS_ASSERT_TRUE(fs::exists(persistence.dir / "data" / "block"));
}

LOGOS_TEST(legacy_data_replaces_an_empty_data_dir) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    std::ofstream(home.storageHome / "data" / "block") << "content";
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    fs::create_directories(persistence.dir / "data");

    LOGOS_ASSERT_TRUE(impl.init(impl.loadConfigOrDefault().value.get<std::string>()));

    LOGOS_ASSERT_TRUE(fs::exists(persistence.dir / "data" / "block"));
}

LOGOS_TEST(legacy_custom_data_moves_to_the_persistence_directory) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.dir / "custom-data");
    std::ofstream(home.dir / "custom-data" / "block") << "content";
    home.writeConfig(json{{"data-dir", (home.dir / "custom-data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(impl.loadConfigOrDefault().value.get<std::string>()));

    LOGOS_ASSERT_TRUE(fs::exists(persistence.dir / "data" / "block"));
}

LOGOS_TEST(legacy_custom_data_dir_follows_the_moved_data) {
    auto t = LogosTestContext("storage_module");
    TempHome home;
    fs::create_directories(home.dir / "custom-data");
    home.writeConfig(json{{"data-dir", (home.dir / "custom-data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    const json loaded = json::parse(impl.loadConfigOrDefault().value.get<std::string>());
    LOGOS_ASSERT_EQ(loaded["data-dir"].get<std::string>(), (persistence.dir / "data").string());
}

LOGOS_TEST(loadConfigOrDefault_reports_an_invalid_legacy_config) {
    auto t = LogosTestContext("storage_module");
    TempHome home;
    home.writeConfig("{ not json");
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    StdLogosResult r = impl.loadConfigOrDefault();

    LOGOS_ASSERT_FALSE(r.success);
}

LOGOS_TEST(init_moves_the_legacy_data_to_the_default_data_dir) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    std::ofstream(home.storageHome / "data" / "block") << "content";
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_TRUE(impl.init(json::object().dump()));

    LOGOS_ASSERT_TRUE(fs::exists(persistence.dir / "data" / "block"));
}

LOGOS_TEST(init_fails_when_the_legacy_data_cannot_be_moved) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_OK);
    TempHome home;
    fs::create_directories(home.storageHome / "data");
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    // A directory that is not empty cannot be replaced.
    fs::create_directories(persistence.dir / "data");
    std::ofstream(persistence.dir / "data" / "block") << "content";

    LOGOS_ASSERT_FALSE(impl.init(impl.loadConfigOrDefault().value.get<std::string>()));
}

LOGOS_TEST(legacy_data_dir_follows_the_data_moved_by_hand) {
    auto t = LogosTestContext("storage_module");
    TempHome home;
    home.writeConfig(json{{"data-dir", (home.storageHome / "data").string()}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    fs::create_directories(persistence.dir / "data");

    const json loaded = json::parse(impl.loadConfigOrDefault().value.get<std::string>());
    LOGOS_ASSERT_EQ(loaded["data-dir"].get<std::string>(), (persistence.dir / "data").string());
}

LOGOS_TEST(legacy_config_is_ignored_when_the_persistence_directory_has_one) {
    auto t = LogosTestContext("storage_module");
    TempHome home;
    home.writeConfig(json{{"nat", "extip:1.2.3.4"}}.dump());
    StorageModuleImpl impl;
    TempPersistence persistence(impl);
    persistence.writeConfig(json{{"nat", "auto"}}.dump());

    const json loaded = json::parse(impl.loadConfigOrDefault().value.get<std::string>());

    LOGOS_ASSERT_EQ(loaded["nat"].get<std::string>(), std::string("auto"));
}

LOGOS_TEST(downloads_forward_privacy_and_advertisement_flags) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    t.mockCFunction("storage_ctx_download_manifest").returns(R"({"datasetSize":2048})");
    // Tries all combinations to rule out hardcoded values. Not much more we can do here anyway.
    for (bool isPrivate : {false, true}) {
        for (bool advertise : {false, true}) {
            LOGOS_ASSERT_TRUE(impl->downloadManifest("cid", isPrivate, advertise).success);
            LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_manifest"]["isPrivate"].get<bool>(), isPrivate);
            LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_manifest"]["advertise"].get<bool>(), advertise);
            storageMockArgs.clear();
            LOGOS_ASSERT_TRUE(impl->fetch("cid", isPrivate, advertise).success);
            LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_fetch"]["isPrivate"].get<bool>(), isPrivate);
            LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_fetch"]["advertise"].get<bool>(), advertise);
            for (bool local : {false, true}) {
                storageMockArgs.clear();
                LOGOS_ASSERT_TRUE(
                    impl->downloadToUrl("cid", "/tmp/download.bin", local, 65536, isPrivate, advertise).success);
                LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_manifest"]["isPrivate"].get<bool>(), isPrivate);
                LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_manifest"]["advertise"].get<bool>(), advertise);
                LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_init"]["isPrivate"].get<bool>(), isPrivate);
                LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_init"]["advertise"].get<bool>(), advertise);
                LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_init"]["local"].get<bool>(), local);

                storageMockArgs.clear();
                LOGOS_ASSERT_TRUE(impl->downloadChunks("cid", local, 65536, isPrivate, advertise).success);
                LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_init"]["isPrivate"].get<bool>(), isPrivate);
                LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_init"]["advertise"].get<bool>(), advertise);
                LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_download_init"]["local"].get<bool>(), local);
            }
        }
    }
    impl->destroy();
    delete impl;
}

LOGOS_TEST(uploads_fetch_and_setAdvertise_forward_advertisement_flags) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    auto path = std::filesystem::temp_directory_path() / "storage-advertise-test.txt";
    std::ofstream(path) << "advertisement test";
    t.mockCFunction("storage_ctx_upload_init").returns("session");
    for (bool advertise : {false, true}) {
        LOGOS_ASSERT_TRUE(impl->uploadInit("file.txt", 65536, advertise).success);
        LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_upload_init"]["advertise"].get<bool>(), advertise);
        storageMockArgs.clear();
        LOGOS_ASSERT_TRUE(impl->uploadUrl(path.string(), 65536, advertise).success);
        LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_upload_init"]["advertise"].get<bool>(), advertise);
        LOGOS_ASSERT_TRUE(impl->fetch("cid", false, advertise).success);
        LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_fetch"]["advertise"].get<bool>(), advertise);
        LOGOS_ASSERT_TRUE(impl->setAdvertise("cid", advertise).success);
        LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_set_advertise"]["advertise"].get<bool>(), advertise);
        LOGOS_ASSERT_EQ(storageMockArgs["storage_ctx_set_advertise"]["cid"].get<std::string>(), std::string("cid"));
    }
    std::filesystem::remove(path);
    impl->destroy();
    delete impl;
}

LOGOS_TEST(upload_progress_listener_emits_storageUploadProgress_event) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    std::string path = (std::filesystem::temp_directory_path() / "storage_module_upload_progress").string();
    {
        std::ofstream f(path, std::ios::binary);
        f << std::string(1000, 'x');
    }

    // The terminal reply would forget the transfer before the event arrives.
    mock_hold_transfer_replies(true);
    t.mockCFunction("storage_ctx_upload_init").returns("0");
    LOGOS_ASSERT_TRUE(impl->uploadUrl(path, 65536, true).success);

    mock_fire_upload_progress("0", 500);
    LOGOS_ASSERT_TRUE(events.has("storageUploadProgress"));

    mock_release_transfer_reply();
    LOGOS_ASSERT_TRUE(events.has("storageUploadDone"));
    mock_hold_transfer_replies(false);

    std::filesystem::remove(path);
    impl->destroy();
    delete impl;
}

LOGOS_TEST(advertisement_operations_report_errors) {
    auto t = LogosTestContext("storage_module");
    StorageModuleImpl uninitialized;
    LOGOS_ASSERT_FALSE(uninitialized.getAdvertise("cid").success);
    LOGOS_ASSERT_FALSE(uninitialized.setAdvertise("cid", true).success);
    auto* impl = createInitializedImpl(t);
    t.mockCFunction("storage_ctx_get_advertise").returns(RET_ERR);
    t.mockCFunction("storage_ctx_set_advertise").returns(RET_ERR);
    LOGOS_ASSERT_FALSE(impl->getAdvertise("cid").success);
    LOGOS_ASSERT_FALSE(impl->setAdvertise("cid", false).success);
    impl->destroy();
    delete impl;
}

LOGOS_TEST(init_does_not_persist_a_rejected_config) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create").returns(RET_ERR);
    StorageModuleImpl impl;
    TempPersistence persistence(impl);

    LOGOS_ASSERT_FALSE(impl.init("{\"data-dir\":\"/tmp/test\"}"));

    LOGOS_ASSERT_FALSE(fs::exists(persistence.dir / "config.json"));
}

LOGOS_TEST(download_chunk_listener_emits_base64_chunk) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    mock_hold_transfer_replies(true);
    LOGOS_ASSERT_TRUE(impl->downloadChunks("QmSomeCid", false, 65536, false, true).success);

    const uint8_t payload[] = {'a', 'b', 'c'};
    mock_fire_download_chunk("QmSomeCid", payload, sizeof(payload));
    LOGOS_ASSERT_TRUE(events.has("storageDownloadProgress"));

    mock_release_transfer_reply();
    mock_hold_transfer_replies(false);

    impl->destroy();
    delete impl;
}

static std::string writeTempFile(const std::string& name, size_t size) {
    std::string path = (std::filesystem::temp_directory_path() / name).string();
    std::ofstream f(path, std::ios::binary);
    f << std::string(size, 'x');
    return path;
}

LOGOS_TEST(download_done_for_an_untracked_cid_is_reported) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    mock_fire_download_done("QmOtherCid", "");

    auto done = events.all("storageDownloadDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    json result = json::parse(done[0].data);
    LOGOS_ASSERT_TRUE(result["success"].get<bool>());
    LOGOS_ASSERT_EQ(result["sessionId"].get<std::string>(), std::string("QmOtherCid"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(download_chunk_after_done_is_dropped) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    mock_hold_transfer_replies(true);
    LOGOS_ASSERT_TRUE(impl->downloadChunks("QmSomeCid", false, 65536, false, true).success);
    mock_hold_transfer_replies(false);
    mock_fire_download_done("QmSomeCid", "");

    const uint8_t payload[] = {'a'};
    mock_fire_download_chunk("QmSomeCid", payload, sizeof(payload));
    LOGOS_ASSERT_FALSE(events.has("storageDownloadProgress"));

    impl->destroy();
    delete impl;
}

LOGOS_TEST(upload_reply_that_overtakes_the_progress_reports_the_rest_first) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    std::string path = writeTempFile("storage_module_upload_after_reply", 1000);

    mock_hold_transfer_replies(true);
    t.mockCFunction("storage_ctx_upload_init").returns("0");
    LOGOS_ASSERT_TRUE(impl->uploadUrl(path, 65536, true).success);
    mock_fire_upload_progress("0", 300);
    mock_release_transfer_reply();
    mock_hold_transfer_replies(false);
    LOGOS_ASSERT_TRUE(events.has("storageUploadDone"));

    auto progress = events.all("storageUploadProgress");
    LOGOS_ASSERT_EQ(progress.size(), static_cast<size_t>(2));
    LOGOS_ASSERT_EQ(json::parse(progress[0].data)["bytes"].get<int>(), 300);
    json last = json::parse(progress[1].data);
    LOGOS_ASSERT_EQ(last["bytes"].get<int>(), 700);
    LOGOS_ASSERT_EQ(last["total"].get<int>(), 1000);

    mock_fire_upload_progress("0", 700);
    LOGOS_ASSERT_EQ(events.all("storageUploadProgress").size(), static_cast<size_t>(2));

    std::filesystem::remove(path);
    impl->destroy();
    delete impl;
}

LOGOS_TEST(uploadUrl_cancels_and_reports_failure_when_dispatch_fails) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    std::string path = writeTempFile("storage_module_upload_dispatch_fails", 1000);

    t.mockCFunction("storage_ctx_upload_init").returns("0");
    t.mockCFunction("storage_ctx_upload_file").returns(RET_ERR);
    LOGOS_ASSERT_FALSE(impl->uploadUrl(path, 65536, true).success);
    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_upload_cancel"));

    auto done = events.all("storageUploadDone");
    LOGOS_ASSERT_EQ(done.size(), static_cast<size_t>(1));
    LOGOS_ASSERT_FALSE(json::parse(done[0].data)["success"].get<bool>());

    mock_fire_upload_progress("0", 500);
    LOGOS_ASSERT_FALSE(events.has("storageUploadProgress"));

    std::filesystem::remove(path);
    impl->destroy();
    delete impl;
}

LOGOS_TEST(upload_progress_of_an_empty_file_is_not_throttled) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    std::string path = writeTempFile("storage_module_upload_empty", 0);

    mock_hold_transfer_replies(true);
    t.mockCFunction("storage_ctx_upload_init").returns("0");
    LOGOS_ASSERT_TRUE(impl->uploadUrl(path, 65536, true).success);

    for (int i = 0; i < 3; i++) {
        mock_fire_upload_progress("0", 5);
    }
    mock_release_transfer_reply();
    mock_hold_transfer_replies(false);

    auto progress = events.all("storageUploadProgress");
    LOGOS_ASSERT_EQ(progress.size(), static_cast<size_t>(3));
    json last = json::parse(progress[2].data);
    LOGOS_ASSERT_EQ(last["bytes"].get<int>(), 5);
    LOGOS_ASSERT_EQ(last["total"].get<int>(), 0);

    std::filesystem::remove(path);
    impl->destroy();
    delete impl;
}

LOGOS_TEST(upload_progress_emits_once_per_percent_with_the_bytes_since_the_last_event) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);
    std::string path = writeTempFile("storage_module_upload_throttle", 1000);

    mock_hold_transfer_replies(true);
    t.mockCFunction("storage_ctx_upload_init").returns("0");
    LOGOS_ASSERT_TRUE(impl->uploadUrl(path, 65536, true).success);

    mock_fire_upload_progress("0", 1);
    mock_fire_upload_progress("0", 2);
    mock_fire_upload_progress("0", 20);
    mock_release_transfer_reply();
    mock_hold_transfer_replies(false);

    auto progress = events.all("storageUploadProgress");
    LOGOS_ASSERT_EQ(progress.size(), static_cast<size_t>(3));
    LOGOS_ASSERT_EQ(json::parse(progress[0].data)["bytes"].get<int>(), 1);
    LOGOS_ASSERT_EQ(json::parse(progress[1].data)["bytes"].get<int>(), 22);
    LOGOS_ASSERT_EQ(json::parse(progress[2].data)["bytes"].get<int>(), 977);

    std::filesystem::remove(path);
    impl->destroy();
    delete impl;
}

LOGOS_TEST(downloadToUrl_fails_on_an_unusable_manifest_datasetSize) {
    const char* manifests[] = {
        R"({"datasetSize":-5})",
        R"({"datasetSize":0})",
        R"({"datasetSize":"abc"})",
        R"({"datasetSize":"-7"})",
        R"({"datasetSize":"99999999999999999999"})",
        R"({"datasetSize":1.5})",
        R"({"datasetSize":null})",
        R"({})",
        "not json",
    };
    for (const char* manifest : manifests) {
        auto t = LogosTestContext("storage_module");
        auto* impl = createInitializedImpl(t);

        t.mockCFunction("storage_ctx_download_manifest").returns(manifest);
        LOGOS_ASSERT_FALSE(
            impl->downloadToUrl("QmSomeCid", "/tmp/logos-storage-test.bin", false, 65536, false, true).success);
        LOGOS_ASSERT_FALSE(t.cFunctionCalled("storage_ctx_download_init"));

        impl->destroy();
        delete impl;
    }
}

LOGOS_TEST(downloadToUrl_reads_a_datasetSize_written_as_a_string) {
    logos_test::EventCapture events;
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_download_manifest").returns(R"({"datasetSize":"2048"})");
    mock_hold_transfer_replies(true);
    LOGOS_ASSERT_TRUE(
        impl->downloadToUrl("QmSomeCid", "/tmp/logos-storage-test.bin", false, 65536, false, true).success);

    const uint8_t block[64] = {};
    mock_fire_download_chunk("QmSomeCid", block, sizeof(block));
    mock_release_transfer_reply();
    mock_hold_transfer_replies(false);

    auto progress = events.all("storageDownloadProgress");
    LOGOS_ASSERT_EQ(progress.size(), static_cast<size_t>(1));
    LOGOS_ASSERT_EQ(json::parse(progress[0].data)["total"].get<int>(), 2048);

    impl->destroy();
    delete impl;
}

LOGOS_TEST(init_destroys_the_node_when_a_listener_fails_to_register) {
    const char* listeners[] = {
        "storage_ctx_add_on_upload_progress_listener",
        "storage_ctx_add_on_download_chunk_listener",
        "storage_ctx_add_on_download_done_listener",
    };
    for (const char* listener : listeners) {
        auto t = LogosTestContext("storage_module");
        t.mockCFunction(std::string(listener) + "_fails").returns(1);
        StorageModuleImpl impl;
        TempPersistence persistence(impl);

        LOGOS_ASSERT_FALSE(impl.init("{\"data-dir\":\"/tmp/test\"}"));
        LOGOS_ASSERT_EQ(t.cFunctionCallCount("storage_ctx_destroy"), 1);
        LOGOS_ASSERT_FALSE(impl.start());
        LOGOS_ASSERT_FALSE(fs::exists(persistence.dir / "config.json"));
    }
}

LOGOS_TEST(aboutToUnload_keeps_the_context_when_stop_fails) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    impl->start();
    t.mockCFunction("storage_ctx_stop_reply_err").returns(1);
    auto watch = watchUnload(impl);
    impl->_logosCoreAboutToUnload_();
    // Deleting the module waits for the unload thread.
    delete impl;

    LOGOS_ASSERT_FALSE(t.cFunctionCalled("storage_ctx_destroy"));
    LOGOS_ASSERT_EQ(watch->finished, 1);
}

LOGOS_TEST(aboutToUnload_keeps_the_context_when_the_node_stays_busy) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_start_pending").returns(1);
    LOGOS_ASSERT_TRUE(impl->start());
    auto watch = watchUnload(impl);
    impl->_logosCoreAboutToUnload_();
    delete impl;

    LOGOS_ASSERT_FALSE(t.cFunctionCalled("storage_ctx_destroy"));
    LOGOS_ASSERT_FALSE(t.cFunctionCalled("storage_ctx_stop"));
    LOGOS_ASSERT_EQ(watch->finished, 1);
}

LOGOS_TEST(aboutToUnload_finishes_when_destroy_fails) {
    auto t = LogosTestContext("storage_module");
    auto* impl = createInitializedImpl(t);

    t.mockCFunction("storage_ctx_destroy").returns(RET_ERR);
    auto watch = watchUnload(impl);
    impl->_logosCoreAboutToUnload_();
    delete impl;

    LOGOS_ASSERT(t.cFunctionCalled("storage_ctx_destroy"));
    LOGOS_ASSERT_EQ(watch->finished, 1);
}

LOGOS_TEST(init_destroys_a_node_created_after_the_timeout) {
    auto t = LogosTestContext("storage_module");
    t.mockCFunction("storage_ctx_create_pending").returns(1);
    StorageModuleImpl impl;

    LOGOS_ASSERT_FALSE(impl.init("{\"data-dir\":\"/tmp/test\"}"));
    LOGOS_ASSERT_FALSE(t.cFunctionCalled("storage_ctx_destroy"));

    mock_release_create(RET_OK);
    LOGOS_ASSERT_EQ(t.cFunctionCallCount("storage_ctx_destroy"), 1);
    LOGOS_ASSERT_FALSE(impl.destroy().success);
}
