use remote_exec_mux::{
    BoxedIo, BoxedIoStream, MuxState, RpcOperation, read_hello, read_request, read_response_json,
    start_client, start_server, write_hello, write_request, write_response, write_welcome,
};
use remote_exec_proto::wire_contract::{Hello, Welcome};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use yamux::Config;

fn boxed(stream: tokio::io::DuplexStream) -> BoxedIo {
    Box::new(stream) as Box<dyn BoxedIoStream>
}

#[tokio::test]
async fn streams_open_in_both_directions() {
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let (client, mut client_inbound, _) = start_client(boxed(client_io), Config::default());
    let (server, mut server_inbound, _) = start_server(boxed(server_io), Config::default());

    let mut client_stream = client.open_stream().await.unwrap();
    client_stream.write_all(b"hello").await.unwrap();
    client_stream.shutdown().await.unwrap();
    let mut server_stream = server_inbound.recv().await.unwrap();
    let mut received = Vec::new();
    server_stream.read_to_end(&mut received).await.unwrap();
    assert_eq!(received, b"hello");

    let mut server_stream = server.open_stream().await.unwrap();
    server_stream.write_all(b"world").await.unwrap();
    server_stream.shutdown().await.unwrap();
    let mut client_stream = client_inbound.recv().await.unwrap();
    let mut received = Vec::new();
    client_stream.read_to_end(&mut received).await.unwrap();
    assert_eq!(received, b"world");
}

#[tokio::test]
async fn handshake_and_rpc_round_trip() {
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let (client, _client_inbound, _) = start_client(boxed(client_io), Config::default());
    let (_server, mut server_inbound, _) = start_server(boxed(server_io), Config::default());

    let mut control = client.open_stream().await.unwrap();
    write_hello(
        &mut control,
        &Hello {
            protocol_version: 3,
            broker_id: "broker-a".to_string(),
            capabilities: vec!["rpc".to_string()],
        },
    )
    .await
    .unwrap();
    let mut server_control = server_inbound.recv().await.unwrap();
    let hello = read_hello(&mut server_control).await.unwrap();
    assert_eq!(hello.broker_id, "broker-a");
    write_welcome(
        &mut server_control,
        &Welcome {
            protocol_version: 3,
            daemon_id: "daemon-a".to_string(),
            instance_id: remote_exec_proto::wire_contract::InstanceId([7; 16]),
            connection_id: "conn-a".to_string(),
            capabilities: vec!["rpc".to_string()],
        },
    )
    .await
    .unwrap();
    let welcome = remote_exec_mux::read_welcome(&mut control).await.unwrap();
    assert_eq!(welcome.connection_id, "conn-a");

    let mut request = client.open_stream().await.unwrap();
    write_request(
        &mut request,
        RpcOperation::TargetInfo,
        &serde_json::json!({"probe": true}),
    )
    .await
    .unwrap();
    request.shutdown().await.unwrap();

    let mut server_request = server_inbound.recv().await.unwrap();
    let (operation, body) = read_request(&mut server_request).await.unwrap();
    assert_eq!(operation, RpcOperation::TargetInfo);
    assert_eq!(
        serde_json::from_slice::<serde_json::Value>(&body).unwrap(),
        serde_json::json!({"probe": true})
    );
    write_response(
        &mut server_request,
        operation,
        &serde_json::json!({"target": "daemon-a"}),
    )
    .await
    .unwrap();

    let response: serde_json::Value = read_response_json(&mut request, operation).await.unwrap();
    assert_eq!(response, serde_json::json!({"target": "daemon-a"}));
}

#[tokio::test]
async fn dropping_the_handle_closes_the_connection() {
    let (client_io, server_io) = tokio::io::duplex(64 * 1024);
    let (client, _, mut client_state) = start_client(boxed(client_io), Config::default());
    let (_server, _, mut server_state) = start_server(boxed(server_io), Config::default());

    drop(client);
    tokio::time::timeout(std::time::Duration::from_secs(2), async {
        loop {
            let client_closed = matches!(&*client_state.borrow_and_update(), MuxState::Closed(_));
            let server_closed = matches!(&*server_state.borrow_and_update(), MuxState::Closed(_));
            if client_closed && server_closed {
                break;
            }
            tokio::select! {
                _ = client_state.changed() => {}
                _ = server_state.changed() => {}
            }
        }
    })
    .await
    .expect("connection should close");
}

#[tokio::test]
async fn full_inbound_queue_rejects_streams_without_stalling_io_or_close() {
    let (client_io, server_io) = tokio::io::duplex(1024 * 1024);
    let (client, _undrained, mut state) = start_client(boxed(client_io), Config::default());
    let (server, mut incoming, _) = start_server(boxed(server_io), Config::default());
    let mut control = client.open_stream().await.unwrap();
    control.write_all(b"initial").await.unwrap();
    let mut peer = incoming.recv().await.unwrap();
    let mut initial = [0; 7];
    peer.read_exact(&mut initial).await.unwrap();

    let mut held = Vec::new();
    for _ in 0..96 {
        let mut stream = server.open_stream().await.unwrap();
        stream.write_all(&[0x80]).await.unwrap();
        held.push(stream);
    }
    let mut byte = [0];
    let rejected = tokio::time::timeout(
        std::time::Duration::from_secs(2),
        held.last_mut().unwrap().read(&mut byte),
    )
    .await
    .expect("excess stream must be rejected even with an undrained inbound queue");
    assert!(matches!(rejected, Err(_) | Ok(0)));
    assert!(!client.is_closed());

    control.write_all(b"alive").await.unwrap();
    let mut message = [0; 5];
    tokio::time::timeout(
        std::time::Duration::from_secs(2),
        peer.read_exact(&mut message),
    )
    .await
    .expect("an existing stream must keep making progress")
    .unwrap();
    assert_eq!(&message, b"alive");
    let _outbound = tokio::time::timeout(std::time::Duration::from_secs(2), client.open_stream())
        .await
        .expect("unrelated outbound opens must keep making progress")
        .unwrap();

    client.close();
    tokio::time::timeout(
        std::time::Duration::from_secs(2),
        state.wait_for(|state| matches!(state, MuxState::Closed(_))),
    )
    .await
    .expect("close must finish without draining inbound")
    .unwrap();
    assert!(client.open_stream().await.is_err());
}
