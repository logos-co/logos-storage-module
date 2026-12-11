// The call surface of the generated library/generated/storage.h, minus the CBOR wire, for unit tests to mock.

#ifndef __libstorage__
#define __libstorage__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RET_OK 0
#define RET_ERR 1
#define RET_MISSING_CALLBACK 2

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t* data;
    size_t len;
} NimFfiBytes;

typedef struct {
    const char** data;
    size_t len;
} StorageSeq_Str;

typedef struct StorageCtx StorageCtx;

typedef void (*StorageCreateFn)(int errCode, StorageCtx* ctx, const char* errMsg, void* userData);
typedef void (*StorageStrReplyFn)(int errCode, const char* const* reply, const char* errMsg, void* userData);

typedef struct {
    const char* cid;
    NimFfiBytes data;
} OnDownloadChunkPayload;

typedef struct {
    const char* cid;
    const char* error;
} OnDownloadDonePayload;

typedef struct {
    const char* sessionId;
    int64_t storedBytes;
} OnUploadProgressPayload;

typedef void (*StorageOnDownloadChunkFn)(const OnDownloadChunkPayload* evt, void* userData);
typedef void (*StorageOnDownloadDoneFn)(const OnDownloadDonePayload* evt, void* userData);
typedef void (*StorageOnUploadProgressFn)(const OnUploadProgressPayload* evt, void* userData);

// No ctx, no callback. The buffer is thread-local and lives until the next call.
const char* storage_version(void);

int storage_ctx_create(const char* configJson, StorageCreateFn onCreated, void* userData);
int storage_ctx_destroy(StorageCtx* ctx);

uint64_t storage_ctx_add_on_download_chunk_listener(StorageCtx* ctx, StorageOnDownloadChunkFn fn, void* userData);
uint64_t storage_ctx_add_on_download_done_listener(StorageCtx* ctx, StorageOnDownloadDoneFn fn, void* userData);
uint64_t storage_ctx_add_on_upload_progress_listener(StorageCtx* ctx, StorageOnUploadProgressFn fn, void* userData);

int storage_ctx_start(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_stop(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);

int storage_ctx_repo(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_peer_id(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_spr(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_network(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_debug(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_get_metrics(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_space(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_list(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);

int storage_ctx_log_level(const StorageCtx* ctx, const char* logLevel, StorageStrReplyFn onReply, void* userData);
int storage_ctx_exists(const StorageCtx* ctx, const char* cid, StorageStrReplyFn onReply, void* userData);
int storage_ctx_delete(const StorageCtx* ctx, const char* cid, StorageStrReplyFn onReply, void* userData);
int storage_ctx_download_cancel(const StorageCtx* ctx, const char* cid, StorageStrReplyFn onReply, void* userData);
int storage_ctx_upload_file(const StorageCtx* ctx, const char* sessionId, StorageStrReplyFn onReply, void* userData);
int storage_ctx_upload_finalize(const StorageCtx* ctx, const char* sessionId, StorageStrReplyFn onReply,
                                void* userData);
int storage_ctx_upload_cancel(const StorageCtx* ctx, const char* sessionId, StorageStrReplyFn onReply, void* userData);
int storage_ctx_get_advertise(const StorageCtx* ctx, const char* cid, StorageStrReplyFn onReply, void* userData);

int storage_ctx_fetch(const StorageCtx* ctx, const char* cid, bool isPrivate, bool advertise, StorageStrReplyFn onReply,
                      void* userData);
int storage_ctx_download_manifest(const StorageCtx* ctx, const char* cid, bool isPrivate, bool advertise,
                                  StorageStrReplyFn onReply, void* userData);
int storage_ctx_set_advertise(const StorageCtx* ctx, const char* cid, bool advertise, StorageStrReplyFn onReply,
                              void* userData);

int storage_ctx_connect(const StorageCtx* ctx, const char* peerId, const StorageSeq_Str* peerAddresses,
                        StorageStrReplyFn onReply, void* userData);
int storage_ctx_upload_init(const StorageCtx* ctx, const char* filepath, uint64_t chunkSize, bool advertise,
                            StorageStrReplyFn onReply, void* userData);
int storage_ctx_upload_chunk(const StorageCtx* ctx, const char* sessionId, const NimFfiBytes* data,
                             StorageStrReplyFn onReply, void* userData);
int storage_ctx_download_init(const StorageCtx* ctx, const char* cid, uint64_t chunkSize, bool local, bool isPrivate,
                              bool advertise, StorageStrReplyFn onReply, void* userData);
int storage_ctx_download_stream(const StorageCtx* ctx, const char* cid, uint64_t chunkSize, const char* filepath,
                                StorageStrReplyFn onReply, void* userData);

int storage_ctx_name_publish(const StorageCtx* ctx, const char* label, const char* cid, uint64_t seqnum,
                             StorageStrReplyFn onReply, void* userData);
int storage_ctx_name_stop_publishing(const StorageCtx* ctx, const char* label, StorageStrReplyFn onReply,
                                     void* userData);
int storage_ctx_name_list(const StorageCtx* ctx, StorageStrReplyFn onReply, void* userData);
int storage_ctx_name_refresh(const StorageCtx* ctx, const char* nameKey, const char* record, StorageStrReplyFn onReply,
                             void* userData);
int storage_ctx_name_resolve(const StorageCtx* ctx, const char* nameKey, StorageStrReplyFn onReply, void* userData);
int storage_ctx_name_resolve_key(const StorageCtx* ctx, const char* peerId, const char* label,
                                 StorageStrReplyFn onReply, void* userData);
int storage_ctx_name_is_key(const StorageCtx* ctx, const char* nameKey, StorageStrReplyFn onReply, void* userData);

#ifdef __cplusplus
}
#endif

#endif /* __libstorage__ */
