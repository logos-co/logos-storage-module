#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <logos_json.h>
#include <logos_module_context.h>
#include <logos_result.h>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

// No extern "C" here: the header has its own, and it pulls in the C runtime.
#include <libstorage.h>

/// Logos Storage Module API.
///
/// Wraps a libstorage node and exposes upload, download, and data-management
/// operations. Synchronous methods return immediately; asynchronous methods
/// report completion through the typed events in the
/// `Asynchronous-completion events` section.
class StorageModuleImpl : public LogosModuleContext {
  public:
    StorageModuleImpl();
    ~StorageModuleImpl();

    /// Load the configuration saved by the last successful init().
    ///
    /// The configuration is read from `config.json` in the persistence directory
    /// that the host gives to the module. It is migrated
    /// to this module version using its `config-version`. Depending on the updates
    /// of logos-storage-nim, some options can be removed or replaced with new ones.
    /// The data-dir, `log-file` and `log-format` are then filled in as init() does.
    /// An unknown `network` is reported as an error.
    ///
    /// Call it before init() and pass its result to init(): init() does not
    /// migrate.
    ///
    /// When there is no existing configuration, returns a suitable default configuration.
    ///
    /// Returns StdLogosResult::value as a JSON string.
    StdLogosResult loadConfigOrDefault();

    /// Create a new storage node instance and configure it.
    ///
    /// `cfg` is a JSON string with the configuration overwriting defaults.
    ///
    /// Example of JSON config:
    /// @code{.json}
    /// {
    ///     "log-level": "info",
    ///     "log-format": "auto",
    ///     "metrics": false,
    ///     "metrics-address": "127.0.0.1",
    ///     "metrics-port": 8008,
    ///     "data-dir": ".cache/storage",
    ///     "listen-ip": "0.0.0.0",
    ///     "listen-port": 0,
    ///     "nat": "auto",
    ///     "net-privkey": "key",
    ///     "bootstrap-node": [],
    ///     "network": "logos.test",
    ///     "mix-enabled": false,
    ///     "max-peers": 160,
    ///     "num-threads": 0,
    ///     "agent-string": "Logos Storage",
    ///     "repo-kind": "fs",
    ///     "storage-quota": 21474836480,
    ///     "block-ttl": "30d",
    ///     "block-mi": "10m",
    ///     "block-mn": 1000,
    ///     "block-retries": 300,
    ///     "log-file": "/tmp/storage-log-624036264.log",
    ///     "nat-schedule-interval": "2m",
    ///     "nat-num-peers-to-ask": 3,
    ///     "nat-max-queue-size": 3,
    ///     "nat-min-confidence": 0.6,
    ///     "nat-observed-addr-min-count": 1,
    ///     "nat-max-relays": 2,
    ///     "nat-port-mapping-discover-timeout": 500,
    ///     "nat-port-mapping-timeout": 500,
    ///     "nat-port-mapping-recheck-period": 300000
    /// }
    /// @endcode
    ///
    /// `cfg` is taken as a configuration suitable for this version of the module - older
    /// configuration strings are not migrated automatically (see `loadConfigOrDefault`).
    /// The data-dir is set if it is not provided.
    /// `log-file` is set to `storage.log` in the persistence directory if it is not provided.
    /// `log-format` is set to `none` if it is not provided.
    /// With no custom bootstrap settings, the node joins `network` through the
    /// bootstrap nodes this module ships for it. With `mix-enabled` true as well,
    /// the node finds the Mix relays and proxies of the network through service discovery.
    /// The bootstrap nodes are not saved but exposed via `nodeConfig()`.
    /// An unknown `network` is rejected.
    ///
    /// It is highly recommended to call `loadConfigOrDefault` first in order to get a configuration up to date
    /// and then to pass this configuration to `init`.
    /// `loadConfigOrDefault` is intended to be called outside of `init`, to avoid
    /// side effects in `init`.
    ///
    /// Do not call init() more than once per instance.
    ///
    /// On success, `cfg` is saved in `config.json` in the persistence directory, where
    /// loadConfigOrDefault() reads it back. A `cfg` without `config-version` is
    /// saved with the current version.
    ///
    /// Returns true on success.  The method is synchronous.
    bool init(const std::string& cfg);

    /// Start the storage node.
    ///
    /// If the node is already running, the call succeeds and emits
    /// `storageStart` immediately. If the node is starting or stopping, the
    /// call fails.
    ///
    /// `storageStart` is emitted once the node is up.
    ///
    /// The returned bool only reports whether the start command was
    /// dispatched. The real outcome arrives later via the `storageStart` event.
    ///
    /// The method is asynchronous.
    bool start();

    /// Stop the storage node.
    ///
    /// If the node is starting or stopping, the call fails.
    ///
    /// Calling start() again after stop() is not supported. To restart the
    /// node, call destroy(), then init(), then start().
    ///
    /// The returned StdLogosResult only reports whether the stop command was
    /// dispatched. The real outcome arrives later via the `storageStop` event.
    ///
    /// The method is asynchronous.
    StdLogosResult stop();

    /// Destroy the storage context and free all resources.
    /// The context lives as long as its node, so this also stops and closes it.
    ///
    /// Fails while the node is starting or stopping.
    ///
    /// Returns StdLogosResult::success = true on success.
    /// The method is synchronous.
    StdLogosResult destroy();

    /// Check whether the storage node is running.
    ///
    /// Returns true after a successful start, and false after a successful
    /// stop or a destroy().
    ///
    /// The method is synchronous.
    bool isRunning();

    /// Get the libstorage version string.
    ///
    /// Named for what it returns: this is the version of the underlying
    /// libstorage (Nim) library, NOT of this module. `version()` cannot be used
    /// for it -- that name is reserved for module identity and must be
    /// `version() -> tstr`, which the generator injects from `metadata.json`.
    ///
    /// Requires neither a started node nor an initialized context.
    /// Returns StdLogosResult::value as a std::string on success.
    /// The method is synchronous.
    StdLogosResult libstorageVersion();

    /// Get this module's version, as declared in `metadata.json`.
    ///
    /// The method is synchronous.
    std::string moduleVersion();

    /// Get the storage data directory path.
    ///
    /// Returns StdLogosResult::value as a std::string on success.
    /// The method is synchronous.
    StdLogosResult dataDir();

    /// Get the Logos network this node was configured for.
    /// The value is empty when the node was configured without network.
    ///
    /// Returns StdLogosResult::value as a std::string on success.
    /// The method is synchronous.
    StdLogosResult network();

    /// Get the configuration the node was created with.
    ///
    /// It is the configuration given to init(), where `network` is replaced by the
    /// bootstrap nodes of that network.
    ///
    /// Returns StdLogosResult::value as a JSON string on success.
    /// The method is synchronous.
    StdLogosResult nodeConfig();

    /// Get the node's peer ID.
    ///
    /// The peer ID is the libp2p peer identity as described at
    /// https://docs.libp2p.io/concepts/fundamentals/peers/
    ///
    /// Returns StdLogosResult::value as a std::string on success.
    /// The method is synchronous.
    StdLogosResult peerId();

    /// Get the node's Signed Peer Record (SPR).
    ///
    /// Returns StdLogosResult::value as a std::string on success.
    /// The method is synchronous.
    StdLogosResult spr();

    /// Get debug information for the node.
    ///
    /// Returns StdLogosResult::value as a JSON object on success:
    /// @code{.json}
    /// {
    ///   "id": string,
    ///   "addrs": [string],
    ///   "spr": string,
    ///   "libp2pPubKey": string,
    ///   "mixPubKey": string,       // null when Mix is not enabled
    ///   "table": {
    ///     "localNode": { "peerId": string, "addresses": [string],
    ///                    "lastSeen": null },
    ///     "nodes": [{ "peerId": string, "addresses": [string],
    ///                 "lastSeen": int }]
    ///   },
    ///   "storage": { "version": string, "revision": string },
    ///   "nat": {
    ///     "reachability": string,
    ///     "clientMode": bool,
    ///     "relayRunning": bool,
    ///     "portMapping": string
    ///   },
    ///   "connections": [{ "peerId": string, "direct": bool }]
    /// }
    /// @endcode
    ///
    /// The method is synchronous.
    StdLogosResult debug();

    /// Collect node metrics for the openmetrics module.
    ///
    /// Implements the openmetrics-module IMetricsSource interface. Returns a
    /// Logos openmetrics-compatible JSON object. On libstorage errors or invalid
    /// payloads, returns: { "metrics": [] }.
    /// @code{.json}
    /// {
    ///   "metrics": [
    ///     {
    ///       "name": string,
    ///       "type": string,
    ///       "help": string,
    ///       "value": number,
    ///       "labels": object
    ///     }
    ///   ]
    /// }
    /// @endcode
    ///
    /// The method is synchronous.
    LogosMap collectMetrics();

    /// Set the log level at runtime.
    ///
    /// `logLevel` must be one of: TRACE, DEBUG, INFO, NOTICE, WARN, ERROR, FATAL
    ///
    /// Returns StdLogosResult::success = true on success.
    /// The method is synchronous.
    StdLogosResult updateLogLevel(const std::string& logLevel);

    /// Connect to a peer.
    ///
    /// Uses `peerAddresses` as explicit dial targets when provided; otherwise
    /// the peer must be discoverable via the DHT using `peerId`.
    ///
    /// The returned StdLogosResult only reports whether the connect command
    /// was dispatched. The real outcome arrives later via the `storageConnect`
    /// event.
    ///
    /// The method is asynchronous.
    StdLogosResult connect(const std::string& peerId, const std::vector<std::string>& peerAddresses);

    /// Upload a local file by absolute path.
    ///
    /// Internally calls storage_ctx_upload_init followed by storage_ctx_upload_file.
    /// If init succeeds but the file upload command fails, the session is
    /// cancelled automatically.
    ///
    /// `filePath`  – absolute path to the file on disk.
    /// `chunkSize` – upload chunk size in bytes (default 65536).
    /// `advertise` – if false, neither announce the dataset to the DHT nor serve it to peers.
    ///
    /// Returns StdLogosResult::value as a session ID string on success.
    ///
    /// The method is asynchronous; progress is signalled via the
    /// `storageUploadProgress` event (throttled to at most one event per %
    /// point) and completion via the `storageUploadDone` event.
    StdLogosResult uploadUrl(const std::string& filePath, int64_t chunkSize, bool advertise);

    /// Create a manual upload session for chunk-by-chunk streaming.
    ///
    /// Use this only when uploadUrl() cannot be used (e.g. you are streaming
    /// data that is not on disk).  After creating a session, send all chunks
    /// with uploadChunk(), then call uploadFinalize() to get the CID.
    ///
    /// `filename`  – used to populate manifest metadata (mimetype, name).
    /// `chunkSize` – upload chunk size in bytes (default 65536).
    /// `advertise` – if false, neither announce the dataset to the DHT nor serve it to peers.
    ///
    /// Returns StdLogosResult::value as the session ID string on success.
    /// The method is synchronous.
    StdLogosResult uploadInit(const std::string& filename, int64_t chunkSize, bool advertise);

    /// Upload a single data chunk for a session created with uploadInit().
    ///
    /// A failed chunk does not corrupt the session; the caller may retry or
    /// call uploadCancel().
    ///
    /// Emits the `storageUploadProgress` event on completion.
    ///
    /// The method is asynchronous.
    StdLogosResult uploadChunk(const std::string& sessionId, const std::string& chunk);

    /// Finalize a manual upload session and retrieve the CID.
    ///
    /// Must be called after all chunks have been sent with uploadChunk().
    ///
    /// Returns StdLogosResult::value as the CID string on success.
    /// The method is synchronous.
    StdLogosResult uploadFinalize(const std::string& sessionId);

    /// Cancel an ongoing upload session.
    ///
    /// Returns StdLogosResult::success = true on success.
    /// The method is synchronous.
    StdLogosResult uploadCancel(const std::string& sessionId);

    /// Download content by CID and write it to a local file.
    ///
    /// Internally fetches the manifest first to obtain the total size (required
    /// for progress throttling); returns an error if the manifest is unavailable.
    ///
    /// `cid`       – content identifier to download.
    /// `filePath`  – destination path on disk.
    /// `local`     – has no effect. The manifest is always fetched first, from
    ///    the network when it is not in local storage.
    /// `chunkSize` – download chunk size in bytes (default 65536).
    /// `isPrivate` – if true, tunnels the download over Mix. Complete privacy
    ///    also requires setting `advertise=false`.
    /// `advertise` – if false, neither announce the dataset to the DHT nor serve it to peers.
    ///
    /// Returns StdLogosResult::value as the session ID (= CID) on success.
    ///
    /// The transfer is asynchronous; progress is signalled via the
    /// `storageDownloadProgress` event (throttled to at most one event per %
    /// point) and completion via the `storageDownloadDone` event.
    ///
    /// The call itself returns only once the manifest is found and the download
    /// is set up. Each of the two can take up to 30 seconds, so give the call a
    /// timeout of more than 60 seconds.
    StdLogosResult downloadToUrl(const std::string& cid, const std::string& filePath, bool local, int64_t chunkSize,
                                 bool isPrivate, bool advertise);

    /// Download content by CID and deliver it as a stream of base64-encoded chunks.
    ///
    /// Use this when you want to process or forward the data without writing it
    /// to disk.  For large files, downloadToUrl() is more efficient as it avoids
    /// the base64 encoding overhead.
    ///
    /// `cid`       – content identifier to download.
    /// `local`     – if true, the call fails when the CID is not in local storage.
    /// `chunkSize` – download chunk size in bytes (default 65536).
    /// `isPrivate` – if true, tunnels the download over Mix. Complete privacy
    ///    also requires setting `advertise=false`.
    /// Returns StdLogosResult::value as the session ID (= CID) on success.
    ///
    /// The transfer is asynchronous; each chunk is delivered via the
    /// `storageDownloadProgress` event (one event per chunk, not throttled) and
    /// completion via the `storageDownloadDone` event.
    ///
    /// The call itself returns only once the download is set up, which can take
    /// up to 30 seconds.
    StdLogosResult downloadChunks(const std::string& cid, bool local, int64_t chunkSize, bool isPrivate,
                                  bool advertise);

    /// Cancel an ongoing download session.
    ///
    /// Returns StdLogosResult::success = true on success.
    /// The method is synchronous.
    StdLogosResult downloadCancel(const std::string& sessionId);

    /// Check whether content identified by CID exists in local storage.
    ///
    /// Returns StdLogosResult::value as bool (true = exists) on success.
    /// The method is synchronous.
    StdLogosResult exists(const std::string& cid);

    /// Fetch content from the network and cache it locally in the background.
    ///
    /// The call first waits for the manifest. The manifest is read from local
    /// storage, or downloaded from the network when it is not there. The call
    /// fails when the manifest is not available after 30 seconds.
    ///
    /// The blocks are then downloaded in the background. No event is emitted
    /// when the background download completes.
    ///
    /// Returns StdLogosResult::success = true once the background download
    /// has started.
    /// The method is synchronous.
    ///
    /// `isPrivate` – if true, tunnels the download over Mix. Complete privacy
    ///    also requires setting `advertise=false`.
    /// `advertise` – if false, neither announce the dataset to the DHT nor serve it to peers.
    StdLogosResult fetch(const std::string& cid, bool isPrivate, bool advertise);

    /// Check whether the dataset is announced to the DHT and served to peers.
    /// Returns StdLogosResult::value as a bool on success. The method is synchronous.
    StdLogosResult getAdvertise(const std::string& cid);

    /// Enable or disable DHT announcements and serving to peers for a dataset.
    /// Published DHT records are not withdrawn; they stop being republished and expire.
    /// Returns StdLogosResult::success = true on success. The method is synchronous.
    StdLogosResult setAdvertise(const std::string& cid, bool advertise);

    /// Share a dataset CID under a name. Publishing again with the
    /// same label points the name to a new dataset CID.
    ///
    /// This method doesn't block: its result only says if the command was sent.
    /// The `storageNamePublishDone` event carries the outcome and the name key.
    /// The publish succeeds even when the DHT can't be reached.
    ///
    /// `seqnum` – optional, the sequence number of the name record. Without it, or
    ///    with 0, the node uses the current Unix time in seconds. It can't be negative
    ///    or lower than the stored one, and it can be equal to it only for the same
    ///    dataset CID.
    StdLogosResult namePublish(const std::string& label, const std::string& cid, std::optional<int64_t> seqnum);

    /// Delete the name record of the label locally: the node stops advertising it.
    /// The name record stays in the DHT until it expires.
    /// This method is synchronous: its result says if the delete succeeded.
    StdLogosResult nameStopPublishing(const std::string& label);

    /// List the names the node publishes.
    ///
    /// Returns StdLogosResult::value as a JSON array on success, one entry per label:
    /// @code{.json}
    /// {
    ///   "label":   string,
    ///   "cid":     string,
    ///   "nameKey": string
    /// }
    /// @endcode
    ///
    /// The method is synchronous.
    StdLogosResult nameList();

    /// Advertise a signed name record of the name key in the DHT, in the background.
    /// The node doesn't keep the name record and doesn't republish it.
    ///
    /// `record` – the signed name record, in base64url. Another key than the
    ///    node's key can sign it. The refresh fails when the record is not valid
    ///    for the name key, when the node holds a newer one, or when the record
    ///    isn't stored on any peer.
    ///
    /// This method doesn't block: its result only says if the command was sent.
    /// The `storageNameRefreshDone` event carries the outcome.
    StdLogosResult nameRefresh(const std::string& nameKey, const std::string& record);

    /// Get the dataset CID that the name key points to, from the DHT.
    ///
    /// This method doesn't block: its result only says if the command was sent.
    /// The `storageNameResolveDone` event carries the dataset CID.
    StdLogosResult nameResolve(const std::string& nameKey);

    /// Get the dataset CID that the peer publishes for the label, from the DHT.
    ///
    /// This method doesn't block: its result only says if the command was sent.
    /// The `storageNameResolveKeyDone` event carries the dataset CID.
    StdLogosResult nameResolveKey(const std::string& peerId, const std::string& label);

    /// Check whether the string is a name key. A dataset CID is not a name key.
    /// It doesn't ask the DHT.
    /// Returns StdLogosResult::value as a bool on success: true for a name key.
    /// The method is synchronous.
    StdLogosResult isNameKey(const std::string& key);

    /// Remove content identified by CID from local storage.
    ///
    /// A large dataset takes a long time, so this method does not block:
    /// the returned StdLogosResult only reports whether the command was
    /// dispatched. The real outcome arrives later via the `storageRemoveDone`
    /// event.
    StdLogosResult remove(const std::string& cid);

    /// Get storage space information.
    ///
    /// Returns StdLogosResult::value as a JSON object on success:
    /// @code{.json}
    /// {
    ///   "totalBlocks":        number,
    ///   "quotaMaxBytes":      number,
    ///   "quotaUsedBytes":     number,
    ///   "quotaReservedBytes": number
    /// }
    /// @endcode
    ///
    /// The method is synchronous.
    StdLogosResult space();

    /// List all manifests stored locally.
    ///
    /// Returns StdLogosResult::value as a JSON array on success; each item:
    /// @code{.json}
    /// {
    ///   "cid":         string,
    ///   "treeCid":     string,
    ///   "datasetSize": number,
    ///   "blockSize":   number,
    ///   "filename":    string,
    ///   "mimetype":    string
    /// }
    /// @endcode
    ///
    /// The method is synchronous.
    StdLogosResult manifests();

    /// Fetch the manifest for a given CID in the background.
    ///
    /// The lookup may query the DHT and can take a long time, so this method
    /// does not block: the returned StdLogosResult only reports whether the
    /// command was dispatched. The real outcome arrives later via the
    /// `storageDownloadManifestDone` event.
    ///
    /// `isPrivate` – if true, tunnels the download over Mix. Complete privacy
    ///    also requires setting `advertise=false`, and running the remainder of the
    ///    download with `isPrivate` set to `true`.
    /// `advertise` – if false, neither announce the manifest to the DHT nor serve it to peers.
    StdLogosResult downloadManifest(const std::string& cid, bool isPrivate, bool advertise);

    /// Import all files from a directory (headless helper).
    ///
    /// Iterates regular files in `path` and calls uploadUrl() with advertisements
    /// enabled for each.
    /// Does not wait for uploads to complete; listen for `storageUploadDone`
    /// events to track results.
    void importFiles(const std::string& path);

    /// @name Asynchronous-completion events
    ///
    /// Each event delivers a single JSON-encoded string `payload`, described
    /// with the event below.
    /// @{
    logos_events :
        /// Emitted when start() has finished starting the node.
        /// @code{.json}
        /// {
        ///   "success": bool,
        ///   "message": string
        /// }
        /// @endcode
        void
        storageStart(const std::string& payload);

    /// Emitted when stop() has finished stopping the node.
    /// @code{.json}
    /// {
    ///   "success": bool,
    ///   "message": string
    /// }
    /// @endcode
    void storageStop(const std::string& payload);

    /// Emitted when connect() has finished connecting to the peer.
    /// @code{.json}
    /// {
    ///   "success": bool,
    ///   "message": string
    /// }
    /// @endcode
    void storageConnect(const std::string& payload);

    /// Emitted as uploadUrl() or uploadChunk() upload data.
    /// `bytes` counts the data since the previous event, not the running total:
    /// add the values up to get the progress.
    /// @code{.json}
    /// {
    ///   "success":   bool,
    ///   "sessionId": string,
    ///   "bytes":     number,       // present on success
    ///   "total":     number,       // file size in bytes
    ///   "error":     string        // present on failure
    /// }
    /// @endcode
    void storageUploadProgress(const std::string& payload);

    /// Emitted when uploadUrl() finishes.
    /// @code{.json}
    /// {
    ///   "success":   bool,
    ///   "sessionId": string,
    ///   "cid":       string,       // present on success
    ///   "error":     string        // present on failure
    /// }
    /// @endcode
    void storageUploadDone(const std::string& payload);

    /// Emitted as downloadToUrl() or downloadChunks() receive data.
    /// `bytes` counts the data since the previous event, not the running total:
    /// add the values up to get the progress.
    /// @code{.json}
    /// {
    ///   "success":   true,
    ///   "sessionId": string,
    ///   "bytes":     number,       // file download (downloadToUrl)
    ///   "total":     number,       // file download; dataset size in bytes
    ///   "chunk":     string        // base64 chunk, stream download (downloadChunks)
    /// }
    /// @endcode
    void storageDownloadProgress(const std::string& payload);

    /// Emitted when downloadToUrl() or downloadChunks() finishes.
    /// @code{.json}
    /// {
    ///   "success":   bool,
    ///   "sessionId": string,
    ///   "error":     string        // present on failure
    /// }
    /// @endcode
    void storageDownloadDone(const std::string& payload);

    /// Emitted when downloadManifest() finishes.
    /// @code{.json}
    /// {
    ///   "success": bool,
    ///   "cid":     string,
    ///   "manifest": {              // present on success
    ///     "manifestVersion": number,
    ///     "treeCid":     string,
    ///     "datasetSize": number,
    ///     "blockSize":   number,
    ///     "filename":    string,
    ///     "mimetype":    string
    ///   },
    ///   "error":   string          // present on failure
    /// }
    /// @endcode
    void storageDownloadManifestDone(const std::string& payload);

    /// Emitted when remove() finishes.
    /// @code{.json}
    /// {
    ///   "success": bool,
    ///   "cid":     string,
    ///   "error":   string          // present on failure
    /// }
    /// @endcode
    void storageRemoveDone(const std::string& payload);

    /// Emitted when namePublish() finishes.
    /// @code{.json}
    /// {
    ///   "success": bool,
    ///   "label":   string,
    ///   "cid":     string,
    ///   "nameKey": string,         // present on success
    ///   "error":   string          // present on failure
    /// }
    /// @endcode
    void storageNamePublishDone(const std::string& payload);

    /// Emitted when nameRefresh() finishes.
    /// @code{.json}
    /// {
    ///   "success": bool,
    ///   "nameKey": string,
    ///   "error":   string          // present on failure
    /// }
    /// @endcode
    void storageNameRefreshDone(const std::string& payload);

    /// Emitted when nameResolve() finishes. `cid` is empty when the DHT has
    /// no name record.
    /// @code{.json}
    /// {
    ///   "success": bool,
    ///   "nameKey": string,
    ///   "cid":     string,         // present on success
    ///   "error":   string          // present on failure
    /// }
    /// @endcode
    void storageNameResolveDone(const std::string& payload);

    /// Emitted when nameResolveKey() finishes. `cid` is empty when the DHT has
    /// no name record.
    /// @code{.json}
    /// {
    ///   "success": bool,
    ///   "peerId":  string,
    ///   "label":   string,
    ///   "cid":     string,         // present on success
    ///   "error":   string          // present on failure
    /// }
    /// @endcode
    void storageNameResolveKeyDone(const std::string& payload);
    /// @}

  protected:
    /// Stop the node and destroy the context before the host
    /// tears the module down.
    ///
    /// The method is asynchronous: it calls unloadFinished() once the
    /// unload ends. When the stop or the destroy fails, it logs the error
    /// and calls it too.
    LogosShutdown aboutToUnload() override;

  private:
    StorageCtx* storageCtx;
    std::string networkName;
    std::string nodeConfigJson;

    std::atomic<bool> nodeRunning{false};
    std::atomic<bool> nodeBusy{false};

    std::thread unloadThread;

    StdLogosResult destroyContext();
    void unload();

    /// The configuration saved by init(): in the persistence directory, or in
    /// `~/.logos_storage` when a version before 5 saved it.
    /// An empty object when there is none.
    nlohmann::json persistedConfig();

    /// Returns true when the config was written.
    bool persistConfig(nlohmann::json config);

    /// The saved configuration, migrated to the current `config-version`.
    nlohmann::json migrateConfigVersion();

    /// Moves the data of a configuration saved before version 5 to the
    /// persistence folder.
    /// Throws when the data cannot be moved.
    void maybeMoveOldData(const nlohmann::json& config);

    /// Shared internal download helper used by downloadToUrl and downloadChunks.
    /// Returns session ID (= cid) on success, empty string on failure.
    std::string downloadChunksInternal(const std::string& cid, const std::string& filepath, bool local,
                                       int64_t chunkSize, bool isPrivate, bool advertise);
};
