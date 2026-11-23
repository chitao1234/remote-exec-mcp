use remote_exec_broker::{BrokerConfig, init_logging, run_until};
use remote_exec_util::shutdown::ShutdownSignal;

fn main() -> anyhow::Result<()> {
    remote_exec_util::init_process_error_mode();
    init_logging();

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
            .ok_or_else(|| anyhow::anyhow!("usage: remote-exec-broker <config-path>"))?;
        let config = BrokerConfig::load(config_path).await?;
        run_until(config, shutdown.wait()).await
    });
    // Process stdio has its own blocking threads. Keep waiting for application
    // blocking jobs (including cancelled file-operation cleanup), then release
    // any Windows close/logoff/shutdown callback waiting on the outer guard.
    drop(runtime);
    result
}
