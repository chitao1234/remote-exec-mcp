#ifndef REX_CONFIG_H
#define REX_CONFIG_H

#include "rex/rex_types.h"
#include "rex/rex_error.h"
#include "rex/rex_log.h"

typedef enum {
    REX_CONNECTION_REVERSE = 0,
    REX_CONNECTION_DIRECT
} rex_connection_mode;

typedef enum {
    REX_TRANSPORT_HTTP = 0
} rex_transport_mode;

typedef struct {
    char target[64];
    char daemon_id[64];
    char reverse_route[64];
    rex_bool reverse_route_set;
    char default_shell[256];
    char workdir[512];
    char reverse_broker_host[128];
    rex_u16 reverse_broker_port;
    char listen_host[128];
    rex_u16 listen_port;
    rex_connection_mode connection_mode;
    rex_transport_mode reverse_transport;
    rex_bool reverse_allow_insecure_http;
    rex_u32 max_open_sessions;
    rex_u32 request_timeout_ms;
    rex_u32 spawn_timeout_ms;
    rex_u32 abandon_timeout_ms;
    rex_u32 replay_window_bytes;
    rex_u32 broker_disconnect_ttl_seconds;
    rex_u32 liveness_interval_ms;
    rex_u32 liveness_timeout_ms;
    rex_u32 liveness_missed_pongs;
    rex_u64 transfer_max_archive_bytes;
    rex_u64 transfer_max_entry_bytes;
    rex_u64 transfer_max_entries;
    rex_u64 transfer_max_path_bytes;
    char expected_broker_id[64];
    char allowed_brokers[256];
    rex_bool allowed_brokers_set;
    rex_u32 max_envelope_bytes;
    rex_bool allow_apply_patch;
    rex_log_level log_level;
} rex_config;

void rex_config_defaults(rex_config *config);
rex_result rex_config_load(rex_config *config, const char *path, rex_error *err);

#endif
