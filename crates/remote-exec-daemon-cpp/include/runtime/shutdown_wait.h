#pragma once

class ShutdownWait {
public:
    // Windows registers before runtime resources are constructed and signals
    // completion after their destruction. POSIX installs handlers after startup
    // acquires the state lock and network session.
    ShutdownWait();
    ~ShutdownWait();

    ShutdownWait(const ShutdownWait&) = delete;
    ShutdownWait& operator=(const ShutdownWait&) = delete;

    bool install_signal_handlers();
    void wait();
    void wake();
};
