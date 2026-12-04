use remote_exec_proto::error::Error as DomainError;
use remote_exec_proto::port_forward::ForwardId;
use remote_exec_proto::public::{
    ForwardPortEntry, ForwardPortPhase, ForwardPortsAction, ForwardPortsInput, ForwardPortsResult,
};
use remote_exec_proto::rpc::RpcErrorCode;

use crate::mcp_server::ToolCallOutput;
use crate::port_forward::{PortForwardFilter, open_forward};

pub async fn forward_ports(
    state: &crate::BrokerState,
    input: ForwardPortsInput,
) -> anyhow::Result<ToolCallOutput> {
    crate::request_context::set_current_targets(input_targets(&input));
    match input {
        ForwardPortsInput::Open {
            listen_side,
            connect_side,
            forwards,
        } => open_forwards(state, listen_side, connect_side, forwards).await,
        ForwardPortsInput::List {
            listen_side,
            connect_side,
            forward_ids,
        } => list_forwards(state, listen_side, connect_side, forward_ids).await,
        ForwardPortsInput::Close { forward_ids } => close_forwards(state, forward_ids).await,
    }
}

fn input_targets(input: &ForwardPortsInput) -> Vec<&str> {
    let mut targets = Vec::new();
    match input {
        ForwardPortsInput::Open {
            listen_side,
            connect_side,
            ..
        } => {
            targets.push(listen_side.as_str());
            targets.push(connect_side.as_str());
        }
        ForwardPortsInput::List {
            listen_side,
            connect_side,
            ..
        } => {
            if let Some(listen_side) = listen_side {
                targets.push(listen_side.as_str());
            }
            if let Some(connect_side) = connect_side {
                targets.push(connect_side.as_str());
            }
        }
        ForwardPortsInput::Close { .. } => {}
    }
    targets
}

fn bad_request(message: &str) -> anyhow::Error {
    anyhow::Error::new(DomainError::new(RpcErrorCode::BadRequest, message))
}

async fn open_forwards(
    state: &crate::BrokerState,
    listen_side_name: String,
    connect_side_name: String,
    forwards: Vec<remote_exec_proto::public::ForwardPortSpec>,
) -> anyhow::Result<ToolCallOutput> {
    if forwards.is_empty() {
        return Err(bad_request("`forwards` must contain at least one entry"));
    }
    if listen_side_name.is_empty() {
        return Err(bad_request("`listen_side` must not be empty"));
    }
    if connect_side_name.is_empty() {
        return Err(bad_request("`connect_side` must not be empty"));
    }

    tracing::info!(
        tool = "forward_ports",
        action = "open",
        listen_side = %listen_side_name,
        connect_side = %connect_side_name,
        forward_count = forwards.len(),
        "port forwards open requested"
    );

    let (listen_side, connect_side) = if listen_side_name == connect_side_name {
        // One target must use one verified identity snapshot for both roles.
        let side = state.port_forward_side(&listen_side_name).await?;
        (side.clone(), side)
    } else {
        tokio::try_join!(
            state.port_forward_side(&listen_side_name),
            state.port_forward_side(&connect_side_name),
        )?
    };
    let forwards = forwards
        .iter()
        .map(crate::port_forward::normalize_spec)
        .collect::<anyhow::Result<Vec<_>>>()?;
    let reservations = state
        .port_forwards
        .reserve_open_batch(
            &listen_side,
            &connect_side,
            &forwards,
            state.port_forward_limits,
        )
        .await?;
    let ids = reservations
        .iter()
        .map(|reservation| reservation.forward_id().clone())
        .collect::<Vec<_>>();
    let interest =
        crate::port_forward::OpenBatchInterest::new(state.port_forwards.clone(), ids.clone());
    let mut reservations = reservations.into_iter().zip(&forwards);
    while let Some((reservation, spec)) = reservations.next() {
        if let Err(error) = open_forward(
            state.port_forwards.clone(),
            reservation,
            state.port_forward_limits,
            listen_side.clone(),
            connect_side.clone(),
            spec,
        )
        .await
        {
            // Release the untouched tail before waiting for actual owners.
            drop(reservations);
            drop(interest);
            // Cancellation transfers no cleanup work to this request. Owners
            // keep progressing if this bounded wait itself is cancelled.
            state.port_forwards.wait_started_batch(&ids).await;
            return Err(error);
        }
    }
    let entries = state.port_forwards.opened_batch(&ids)?;
    let handoff = state.port_forwards.handoff(&entries).with_batch(interest);
    let output = finish_forward_ports(
        ForwardPortsAction::Open,
        entries,
        !state.disable_structured_content,
    )?
    .with_forward_handoff(handoff);

    tracing::info!(
        tool = "forward_ports",
        action = "open",
        opened_forwards = ids.len(),
        "port forwards opened"
    );

    Ok(output)
}

async fn list_forwards(
    state: &crate::BrokerState,
    listen_side: Option<String>,
    connect_side: Option<String>,
    forward_ids: Vec<ForwardId>,
) -> anyhow::Result<ToolCallOutput> {
    tracing::info!(
        tool = "forward_ports",
        action = "list",
        "port forwards list requested"
    );
    let entries = state
        .port_forwards
        .list(&PortForwardFilter {
            listen_side,
            connect_side,
            forward_ids,
        })
        .await;
    tracing::info!(
        tool = "forward_ports",
        action = "list",
        forward_count = entries.len(),
        "port forwards listed"
    );
    let handoff = state.port_forwards.handoff(&entries);
    Ok(finish_forward_ports(
        ForwardPortsAction::List,
        entries,
        !state.disable_structured_content,
    )?
    .with_forward_handoff(handoff))
}

async fn close_forwards(
    state: &crate::BrokerState,
    forward_ids: Vec<ForwardId>,
) -> anyhow::Result<ToolCallOutput> {
    anyhow::ensure!(
        !forward_ids.is_empty(),
        "`forward_ids` must contain at least one entry"
    );
    tracing::info!(
        tool = "forward_ports",
        action = "close",
        forward_count = forward_ids.len(),
        "port forwards close requested"
    );
    let entries = state.port_forwards.close(&forward_ids).await?;
    tracing::info!(
        tool = "forward_ports",
        action = "close",
        closed_forwards = entries.len(),
        "port forwards closed"
    );
    let handoff = state.port_forwards.handoff(&entries);
    Ok(finish_forward_ports(
        ForwardPortsAction::Close,
        entries,
        !state.disable_structured_content,
    )?
    .with_forward_handoff(handoff))
}

fn finish_forward_ports(
    action: ForwardPortsAction,
    mut forwards: Vec<ForwardPortEntry>,
    structured: bool,
) -> anyhow::Result<ToolCallOutput> {
    for entry in &mut forwards {
        if let Some(error) = entry.error.take() {
            entry.error = Some(crate::error_context::render(error));
        }
        if let Some(cleanup) = &mut entry.cleanup {
            for side in &mut cleanup.unconfirmed {
                side.error = crate::error_context::render(side.error.clone());
            }
        }
    }
    let result = ForwardPortsResult { action, forwards };
    ToolCallOutput::text_result(format_forward_ports_text(&result), result, structured)
}

fn format_forward_ports_text(result: &ForwardPortsResult) -> String {
    if result.forwards.is_empty() {
        return "No port forwards.".to_string();
    }

    if result.action == ForwardPortsAction::Close {
        return format_entry_section("Port forward close results", &result.forwards);
    }

    let (ready, not_ready): (Vec<_>, Vec<_>) =
        result.forwards.iter().partition(|entry| is_ready(entry));
    let mut sections = Vec::new();
    if !ready.is_empty() {
        sections.push(format_entry_section("Ready port forwards", &ready));
    }
    if !not_ready.is_empty() {
        sections.push(format_entry_section("Not ready", &not_ready));
    }
    sections.join("\n")
}

fn format_entry_section<T>(heading: &str, entries: &[T]) -> String
where
    T: std::borrow::Borrow<ForwardPortEntry>,
{
    let lines = entries
        .iter()
        .map(|entry| {
            let entry = entry.borrow();
            format!(
                "- {}: {} on `{}` -> {} on `{}` ({}){}",
                entry.forward_id,
                entry.listen_endpoint,
                entry.listen_side,
                entry.connect_endpoint,
                entry.connect_side,
                format_protocol(entry.protocol),
                failed_error_suffix(entry)
            )
        })
        .collect::<Vec<_>>();
    format!("{heading}:\n{}", lines.join("\n"))
}

fn is_ready(entry: &ForwardPortEntry) -> bool {
    entry.phase == ForwardPortPhase::Ready
}

fn failed_error_suffix(entry: &ForwardPortEntry) -> String {
    let phase = match entry.phase {
        ForwardPortPhase::Opening => "opening",
        ForwardPortPhase::Ready => "ready",
        ForwardPortPhase::Reconnecting => "reconnecting",
        ForwardPortPhase::Closing => "closing",
        ForwardPortPhase::Closed => "closed",
        ForwardPortPhase::Failed => "failed",
    };
    let mut suffix = format!(", phase={phase}");
    if let Some(error) = &entry.error {
        suffix.push_str(&format!(", error={error}"));
    }
    if let Some(cleanup) = &entry.cleanup {
        let sides = cleanup
            .unconfirmed
            .iter()
            .map(|side| format!("{}: {}", side.side, side.error))
            .collect::<Vec<_>>()
            .join("; ");
        suffix.push_str(&format!(", remote_cleanup_unconfirmed=[{sides}]"));
    }
    suffix
}

fn format_protocol(protocol: remote_exec_proto::public::ForwardPortProtocol) -> &'static str {
    match protocol {
        remote_exec_proto::public::ForwardPortProtocol::Tcp => "tcp",
        remote_exec_proto::public::ForwardPortProtocol::Udp => "udp",
    }
}
