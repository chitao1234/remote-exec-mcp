use remote_exec_util::shutdown::ShutdownSignal;

fn main() -> anyhow::Result<()> {
    remote_exec_util::init_process_error_mode();
    remote_exec_daemon::logging::init_logging();

    let runtime = tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()?;
    let mut shutdown = {
        let _entered = runtime.enter();
        ShutdownSignal::new()?
    };
    let result = runtime.block_on(async {
        let config_path = std::env::args()
            .nth(1)
            .ok_or_else(|| anyhow::anyhow!("usage: remote-exec-daemon <config-path>"))?;
        let config = remote_exec_daemon::config::DaemonConfig::load(config_path).await?;
        remote_exec_daemon::run_until(config, shutdown.wait()).await
    });
    // Keep close/logoff/shutdown callbacks waiting through runtime teardown as
    // well as the daemon's resource-owner cleanup.
    drop(runtime);
    result
}
