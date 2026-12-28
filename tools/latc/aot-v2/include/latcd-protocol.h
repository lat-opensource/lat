#ifndef LATCD_PROTOCOL_H
#define LATCD_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <sys/un.h>

#define LATCD_REQUEST_MAGIC UINT32_C(0x4c415444)

/* Persistent first byte of the existing cache owner lock. */
#define LATCD_CACHE_OWNER_LOCK ".latcd.lock"
#define LATCD_CACHE_MULTI 'M'
#define LATCD_CACHE_DEFERRED 'D'
#define LATCD_DEFERRED_CONFIG ".deferred-config"
#define LATCD_DEFERRED_DIRTY ".deferred-dirty"
#define LATCD_CACHE_SINGLE_COLD 'S'
#define LATCD_CACHE_SINGLE_WARM 'W'
#define LATCD_CACHE_SINGLE_LIVE 'L'
#define LATCD_CHANNEL_REQUEST_MAGIC UINT32_C(0x4c415443)
#define LATCD_RESPONSE_MAGIC UINT32_C(0x4c415452)
#define LATCD_PROTOCOL_VERSION 4u
#define LATCD_RESPONSE_MESSAGE_SIZE 192u

enum LatcdPriority {
    LATCD_PRIORITY_BACKGROUND = 0,
    LATCD_PRIORITY_LIBRARY = 100,
    LATCD_PRIORITY_STARTUP = 200,
    LATCD_PRIORITY_OFFLINE_HEAVY = 201,
};

enum LatcdOperation {
    LATCD_OP_SUBMIT_KEYS = 1,
    LATCD_OP_FLUSH_SOURCE = 2,
    LATCD_OP_FLUSH_ALL = 3,
    LATCD_OP_PRECOMPILE_SOURCE = 4,
    LATCD_OP_HELLO = 5,
    LATCD_OP_SUBMIT_STATIC_KEYS = 6,
    LATCD_OP_OPEN_CHANNEL = 7,
    /* source_fd + immutable translation-config fd; sequence is slot capacity.
     * Success registers a recoverable stream, not accepted/published keys.
     */
    LATCD_OP_REGISTER_JOURNAL = 8,
    /* Collect receipts and admit them through the normal compile queue. */
    LATCD_OP_COLLECT_JOURNALS = 9,
    /* Like REGISTER_JOURNAL, but success also returns one stream directory fd. */
    LATCD_OP_REGISTER_JOURNAL_CAPABILITY = 10,
    /* source_fd + sealed config fd; request_id selects the 64-bit epoch prefix
     * and sequence is the executable RVA. Daemon commits flags CODE64|PARALLEL.
     */
    LATCD_OP_APPEND_JOURNAL = 11,
    /* Lifecycle-only requests. request_id is the session token and sequence is
     * the participant token. Attach and heartbeat are idempotent; detach is
     * idempotent and never creates a session. */
    LATCD_OP_SESSION_ATTACH = 12,
    LATCD_OP_SESSION_HEARTBEAT = 13,
    LATCD_OP_SESSION_DETACH = 14,
    /* Runtime keys associated with a live runner session. request_id is the
     * session token and sequence is the per-submission compiler request ID.
     * The daemon unions the canonical source key set but defers compilation
     * until session close or an explicit flush barrier. */
    LATCD_OP_SUBMIT_SESSION_KEYS = 15,
    /* Cold single-generation requests append a sealed configuration fd to
     * their legacy source/TBSET descriptors, before any channel reply fd. */
    LATCD_OP_SUBMIT_SINGLE_KEYS = 16,
    LATCD_OP_SUBMIT_SINGLE_SESSION_KEYS = 17,
    LATCD_OP_PRECOMPILE_SINGLE_SOURCE = 18,
    /* Offline static keys are required for publication, not a runtime profile. */
    LATCD_OP_SUBMIT_SINGLE_STATIC_KEYS = 19,
    /* One sealed fd of LatcdStaticGroupEntry records; make ready, do not wait. */
    LATCD_OP_READY_STATIC_GROUP = 20,
    /* Source and effective config in; read-only raw TBSET out. Keep the
     * connection open until compile admission or close it to cancel. */
    LATCD_OP_PREPARE_OFFLINE_PLAN = 21,
    /* Source and sealed config, no TBSET. request_id is the session token;
     * sequence is its currently attached participant token. */
    LATCD_OP_REGISTER_SINGLE_SESSION_SOURCE = 22,
    /* Sealed NUL-delimited absolute paths and sealed config, no source fd. */
    LATCD_OP_MARK_SINGLE_SESSION_PATHS = 23,
};

#define LATCD_MAX_STATIC_GROUP 32u
#define LATCD_COLD_PATH_BYTES 65536u
#define LATCD_OFFLINE_CFG_MAX_THREADS 4u

typedef struct LatcdStaticGroupEntry {
    char source_sha256[64];
    uint64_t accepted_sequence;
} LatcdStaticGroupEntry;

enum LatcdStatus {
    LATCD_STATUS_OK = 0,
    LATCD_STATUS_BAD_REQUEST = 1,
    LATCD_STATUS_BAD_SOURCE = 2,
    LATCD_STATUS_COMPILE_FAILED = 3,
    LATCD_STATUS_INVALID_MODULE = 4,
    LATCD_STATUS_IO_ERROR = 5,
    LATCD_STATUS_QUEUE_FULL = 6,
    LATCD_STATUS_NEGATIVE_CACHE = 7,
};

typedef struct LatcdRequestV2 {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t operation;
    uint32_t priority;
    uint64_t request_id;
    /* PREPARE_OFFLINE_PLAN uses this for the CFG budget; zero means serial. */
    uint64_t sequence;
} LatcdRequestV2;

typedef struct LatcdResponseV2 {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    int32_t status;
    uint32_t reserved;
    uint64_t request_id;
    uint64_t accepted_sequence;
    uint64_t published_sequence;
    uint8_t source_sha256[32];
    char message[LATCD_RESPONSE_MESSAGE_SIZE];
} LatcdResponseV2;

int latcd_send_request(int socket_fd, int source_fd, int keys_fd,
                       const LatcdRequestV2 *request,
                       char *error, size_t error_size);
int latcd_receive_request(int socket_fd, LatcdRequestV2 *request,
                          int *source_fd, int *keys_fd,
                          char *error, size_t error_size);
/* Connected channels use a separate reply socket for every inherited sender. */
int latcd_send_channel_request(int socket_fd, int source_fd, int keys_fd,
                               int reply_fd, const LatcdRequestV2 *request,
                               char *error, size_t error_size);
int latcd_receive_channel_request(int socket_fd, LatcdRequestV2 *request,
                                  int *source_fd, int *keys_fd, int *reply_fd,
                                  char *error, size_t error_size);
/* reply_fd >= 0 (send) or a non-NULL reply output (receive) selects the
 * channel framing. config_fd is required only by the configured operations. */
int latcd_send_request_with_config(int socket_fd, int source_fd, int keys_fd,
                                    int config_fd, int reply_fd,
                                    const LatcdRequestV2 *request,
                                    char *error, size_t error_size);
int latcd_receive_request_with_config(int socket_fd, LatcdRequestV2 *request,
                                       int *source_fd, int *keys_fd,
                                       int *config_fd, int *reply_fd,
                                       char *error, size_t error_size);
int latcd_send_response(int socket_fd, const LatcdResponseV2 *response,
                        char *error, size_t error_size);
int latcd_receive_response(int socket_fd, LatcdResponseV2 *response,
                           char *error, size_t error_size);
/* The fd is transferred only with an OK response. Receivers reject unexpected,
 * missing or truncated ancillary data and close every received fd on failure.
 * A non-NULL output expects exactly one fd on success, zero on rejection.
 */
int latcd_send_response_fd(int socket_fd, const LatcdResponseV2 *response,
                           int fd, char *error, size_t error_size);
int latcd_receive_response_fd(int socket_fd, LatcdResponseV2 *response,
                              int *fd, char *error, size_t error_size);

/* Keep directory_fd open through bind/connect when a pathname exceeds sun_path. */
int latcd_socket_address(const char *path, struct sockaddr_un *address,
                         int *directory_fd, char *error, size_t error_size);

_Static_assert(sizeof(LatcdRequestV2) == 32,
               "latcd request ABI size changed");
_Static_assert(sizeof(LatcdResponseV2) == 264,
               "latcd response ABI size changed");

#endif
