#pragma once

struct DaemonConfig;

struct DaemonCapabilities {
    DaemonCapabilities();

    bool supports_exec;
    bool supports_apply_patch;
    bool supports_pty;
    bool supports_image_read;
    bool supports_transfer_compression;
    bool supports_port_forward;
    // Always advertised: the broker decides whether to expose remote_read,
    // remote_write, and remote_edit through its own [tools.file] config.
    bool supports_file_tools;
};

DaemonCapabilities detect_daemon_capabilities(const DaemonConfig& config);
