use remote_exec_mux::{read_frame, write_json};
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::wire_contract::{
    ForwardAccept, ForwardDial, ForwardProtocol, ForwardRegister, ForwardRegisterAck, ForwardRole,
};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream, UdpSocket};

mod support;

use support::spawn;
use support::test_helpers::DEFAULT_TEST_TARGET;

fn free_port() -> u16 {
    let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
    listener.local_addr().unwrap().port()
}

fn free_udp_port() -> u16 {
    let socket = std::net::UdpSocket::bind("127.0.0.1:0").unwrap();
    socket.local_addr().unwrap().port()
}

async fn register(
    mux: &mut support::mux_client::TestMux,
    role: ForwardRole,
    protocol: ForwardProtocol,
    listen_endpoint: String,
    connect_endpoint: String,
) {
    mux.send_control(
        MessageKind::ForwardRegister,
        &ForwardRegister {
            forward_id: "fwd-test".to_string(),
            role,
            protocol,
            listen_endpoint,
            connect_endpoint,
        },
    )
    .await;
    let ack: ForwardRegisterAck = mux.read_control(MessageKind::ForwardRegisterAck).await;
    assert_eq!(ack.forward_id, "fwd-test");
    assert!(ack.error.is_none(), "{:?}", ack.error);
}

#[tokio::test]
async fn tcp_forward_relays_through_both_daemon_roles() {
    let listen_fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let connect_fixture = spawn::spawn_daemon("builder-b").await;
    let echo = support::spawn_tcp_echo().await;
    let port = free_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        let mut accepted = inbound.recv().await.expect("forward accept stream");
        let (kind, body) = read_frame(&mut accepted).await.unwrap();
        assert_eq!(kind, MessageKind::ForwardAccept);
        let accept: ForwardAccept = serde_json::from_slice(&body).unwrap();
        assert_eq!(accept.forward_id, "fwd-test");

        let mut dialed = connect_client.open_stream().await.unwrap();
        write_json(
            &mut dialed,
            MessageKind::ForwardDial,
            &ForwardDial {
                forward_id: accept.forward_id,
                stream_seq: accept.stream_seq,
                peer: accept.peer,
            },
        )
        .await
        .unwrap();
        let _ = tokio::io::copy_bidirectional(&mut accepted, &mut dialed).await;
    });

    let mut socket = TcpStream::connect(listen_endpoint).await.unwrap();
    socket.write_all(b"hello-forward").await.unwrap();
    let mut buffer = [0u8; 13];
    socket.read_exact(&mut buffer).await.unwrap();
    assert_eq!(&buffer, b"hello-forward");

    drop(socket);
    relay.abort();
}

#[tokio::test]
async fn udp_forward_relays_datagrams_and_replies() {
    let listen_fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let connect_fixture = spawn::spawn_daemon("builder-b").await;
    let echo = support::spawn_udp_echo().await;
    let port = free_udp_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Udp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        let mut listen_stream = inbound.recv().await.expect("UDP forward stream");
        let (kind, body) = read_frame(&mut listen_stream).await.unwrap();
        assert_eq!(kind, MessageKind::ForwardAccept);
        let _: ForwardAccept = serde_json::from_slice(&body).unwrap();

        let mut connect_stream = connect_client.open_stream().await.unwrap();
        write_json(
            &mut connect_stream,
            MessageKind::ForwardDial,
            &ForwardDial {
                forward_id: "fwd-test".to_string(),
                stream_seq: 0,
                peer: String::new(),
            },
        )
        .await
        .unwrap();
        let _ = tokio::io::copy_bidirectional(&mut listen_stream, &mut connect_stream).await;
    });

    let client = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    client
        .send_to(b"udp-forward", listen_endpoint.as_str())
        .await
        .unwrap();
    let mut buffer = [0u8; 32];
    let (length, _) = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        client.recv_from(&mut buffer),
    )
    .await
    .expect("UDP reply timed out")
    .unwrap();
    assert_eq!(&buffer[..length], b"udp-forward");

    relay.abort();
}

#[tokio::test]
async fn tcp_forward_rejects_streams_at_the_daemon_limit() {
    let listen_fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "[port_forward_limits]\nmax_active_tcp_streams = 1\n",
    )
    .await;
    let connect_fixture = spawn::spawn_daemon("builder-b").await;
    let echo = support::spawn_tcp_echo().await;
    let port = free_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        while let Some(mut accepted) = inbound.recv().await {
            let (kind, body) = read_frame(&mut accepted).await.unwrap();
            assert_eq!(kind, MessageKind::ForwardAccept);
            let accept: ForwardAccept = serde_json::from_slice(&body).unwrap();
            let mut dialed = connect_client.open_stream().await.unwrap();
            write_json(
                &mut dialed,
                MessageKind::ForwardDial,
                &ForwardDial {
                    forward_id: accept.forward_id,
                    stream_seq: accept.stream_seq,
                    peer: accept.peer,
                },
            )
            .await
            .unwrap();
            tokio::spawn(async move {
                let _ = tokio::io::copy_bidirectional(&mut accepted, &mut dialed).await;
            });
        }
    });

    let mut first = TcpStream::connect(&listen_endpoint).await.unwrap();
    first.write_all(b"one").await.unwrap();
    let mut buffer = [0u8; 3];
    tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.read_exact(&mut buffer),
    )
    .await
    .expect("first stream should relay")
    .unwrap();
    assert_eq!(&buffer, b"one");

    let mut rejected = TcpStream::connect(&listen_endpoint).await.unwrap();
    let _ = rejected.write_all(b"two").await;
    let mut byte = [0u8; 1];
    match tokio::time::timeout(std::time::Duration::from_secs(2), rejected.read(&mut byte)).await {
        Ok(Ok(0)) | Ok(Err(_)) => {}
        Ok(Ok(read)) => panic!("stream over the daemon limit relayed {read} bytes"),
        Err(_) => panic!("stream over the daemon limit was not rejected"),
    }

    drop(first);
    let mut recovered = false;
    for _ in 0..40 {
        let Ok(mut stream) = TcpStream::connect(&listen_endpoint).await else {
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
            continue;
        };
        if stream.write_all(b"three").await.is_err() {
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
            continue;
        }
        let mut buffer = [0u8; 5];
        match tokio::time::timeout(
            std::time::Duration::from_millis(500),
            stream.read_exact(&mut buffer),
        )
        .await
        {
            Ok(Ok(_)) if &buffer == b"three" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(std::time::Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "stream capacity did not return after the relay closed"
    );
    relay.abort();
}

#[tokio::test]
async fn udp_forward_rejects_peers_at_the_daemon_limit() {
    let listen_fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let connect_fixture = spawn::spawn_daemon_with_extra_config(
        "builder-b",
        "[port_forward_limits]\nmax_udp_binds = 1\n",
    )
    .await;
    let echo = support::spawn_udp_echo().await;
    let port = free_udp_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Udp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        let mut listen_stream = inbound.recv().await.expect("UDP forward stream");
        let (kind, body) = read_frame(&mut listen_stream).await.unwrap();
        assert_eq!(kind, MessageKind::ForwardAccept);
        let _: ForwardAccept = serde_json::from_slice(&body).unwrap();

        let mut connect_stream = connect_client.open_stream().await.unwrap();
        write_json(
            &mut connect_stream,
            MessageKind::ForwardDial,
            &ForwardDial {
                forward_id: "fwd-test".to_string(),
                stream_seq: 0,
                peer: String::new(),
            },
        )
        .await
        .unwrap();
        let _ = tokio::io::copy_bidirectional(&mut listen_stream, &mut connect_stream).await;
    });

    let first = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    first
        .send_to(b"peer-one", listen_endpoint.as_str())
        .await
        .unwrap();
    let mut buffer = [0u8; 32];
    let (length, _) = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.recv_from(&mut buffer),
    )
    .await
    .expect("first UDP peer should relay")
    .unwrap();
    assert_eq!(&buffer[..length], b"peer-one");

    let second = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    second
        .send_to(b"peer-two", listen_endpoint.as_str())
        .await
        .unwrap();
    let rejected = tokio::time::timeout(
        std::time::Duration::from_millis(500),
        second.recv_from(&mut buffer),
    )
    .await;
    assert!(
        rejected.is_err(),
        "second UDP peer should be rejected at the daemon limit"
    );

    first
        .send_to(b"peer-one-again", listen_endpoint.as_str())
        .await
        .unwrap();
    let (length, _) = tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.recv_from(&mut buffer),
    )
    .await
    .expect("existing UDP peer should stay usable")
    .unwrap();
    assert_eq!(&buffer[..length], b"peer-one-again");

    relay.abort();
}

#[tokio::test]
async fn tcp_forward_rejects_streams_at_the_connect_daemon_limit() {
    let listen_fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let connect_fixture = spawn::spawn_daemon_with_extra_config(
        "builder-b",
        "[port_forward_limits]\nmax_active_tcp_streams = 1\n",
    )
    .await;
    let echo = support::spawn_tcp_echo().await;
    let port = free_port();
    let listen_endpoint = format!("127.0.0.1:{port}");
    let mut listen_mux = support::mux_client::connect(listen_fixture.addr, "broker-test").await;
    let mut connect_mux = support::mux_client::connect(connect_fixture.addr, "broker-test").await;

    register(
        &mut listen_mux,
        ForwardRole::Listen,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;
    register(
        &mut connect_mux,
        ForwardRole::Connect,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    let support::mux_client::TestMux {
        client: connect_client,
        control: _connect_control,
        inbound: _,
        ..
    } = connect_mux;
    let support::mux_client::TestMux {
        client: _listen_client,
        control: _listen_control,
        mut inbound,
        ..
    } = listen_mux;
    let relay = tokio::spawn(async move {
        while let Some(mut accepted) = inbound.recv().await {
            let (kind, body) = read_frame(&mut accepted).await.unwrap();
            assert_eq!(kind, MessageKind::ForwardAccept);
            let accept: ForwardAccept = serde_json::from_slice(&body).unwrap();
            let mut dialed = connect_client.open_stream().await.unwrap();
            write_json(
                &mut dialed,
                MessageKind::ForwardDial,
                &ForwardDial {
                    forward_id: accept.forward_id,
                    stream_seq: accept.stream_seq,
                    peer: accept.peer,
                },
            )
            .await
            .unwrap();
            tokio::spawn(async move {
                let _ = tokio::io::copy_bidirectional(&mut accepted, &mut dialed).await;
            });
        }
    });

    let mut first = TcpStream::connect(&listen_endpoint).await.unwrap();
    first.write_all(b"one").await.unwrap();
    let mut buffer = [0u8; 3];
    tokio::time::timeout(
        std::time::Duration::from_secs(5),
        first.read_exact(&mut buffer),
    )
    .await
    .expect("first stream should relay")
    .unwrap();
    assert_eq!(&buffer, b"one");

    let mut rejected = TcpStream::connect(&listen_endpoint).await.unwrap();
    let _ = rejected.write_all(b"two").await;
    let mut byte = [0u8; 1];
    match tokio::time::timeout(std::time::Duration::from_secs(2), rejected.read(&mut byte)).await {
        Ok(Ok(0)) | Ok(Err(_)) => {}
        Ok(Ok(read)) => panic!("connect-side stream over the daemon limit relayed {read} bytes"),
        Err(_) => panic!("connect-side stream over the daemon limit was not rejected"),
    }

    drop(first);
    let mut recovered = false;
    for _ in 0..40 {
        let Ok(mut stream) = TcpStream::connect(&listen_endpoint).await else {
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
            continue;
        };
        if stream.write_all(b"three").await.is_err() {
            tokio::time::sleep(std::time::Duration::from_millis(25)).await;
            continue;
        }
        let mut buffer = [0u8; 5];
        match tokio::time::timeout(
            std::time::Duration::from_millis(500),
            stream.read_exact(&mut buffer),
        )
        .await
        {
            Ok(Ok(_)) if &buffer == b"three" => {
                recovered = true;
                break;
            }
            _ => tokio::time::sleep(std::time::Duration::from_millis(25)).await,
        }
    }
    assert!(
        recovered,
        "connect-side stream capacity did not return after the relay closed"
    );
    relay.abort();
}

#[tokio::test]
async fn tcp_forward_register_reports_bind_conflict() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let occupied = TcpListener::bind("127.0.0.1:0").await.unwrap();
    let endpoint = occupied.local_addr().unwrap().to_string();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    mux.send_control(
        MessageKind::ForwardRegister,
        &ForwardRegister {
            forward_id: "fwd-conflict".to_string(),
            role: ForwardRole::Listen,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: endpoint.clone(),
            connect_endpoint: "127.0.0.1:9".to_string(),
        },
    )
    .await;
    let ack: ForwardRegisterAck = mux.read_control(MessageKind::ForwardRegisterAck).await;
    assert_eq!(ack.forward_id, "fwd-conflict");
    let error = ack.error.expect("bind conflict should fail");
    assert_eq!(error.kind, "conflict");
    assert_eq!(error.code, "port_in_use");
    assert_eq!(error.details["address_in_use"], endpoint);
    assert_eq!(error.details["system_error"], "address_in_use");
    assert!(error.details["os_code"].is_number());
}

#[tokio::test]
async fn tcp_forward_register_reports_unresolvable_endpoint() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let endpoint = "does-not-exist.invalid:12345".to_string();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-test").await;

    mux.send_control(
        MessageKind::ForwardRegister,
        &ForwardRegister {
            forward_id: "fwd-unresolved".to_string(),
            role: ForwardRole::Listen,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: endpoint.clone(),
            connect_endpoint: "127.0.0.1:9".to_string(),
        },
    )
    .await;
    let ack: ForwardRegisterAck = mux.read_control(MessageKind::ForwardRegisterAck).await;
    let error = ack.error.expect("unresolvable endpoint should fail");
    assert_eq!(error.kind, "not_found");
    assert_eq!(error.code, "unknown_endpoint");
    assert_eq!(error.details["endpoint"], endpoint);
    assert!(error.details["system_error"].is_string());
}

#[tokio::test]
async fn forward_quota_exhaustion_reports_broker_scope() {
    let fixture = spawn::spawn_daemon_with_extra_config(
        DEFAULT_TEST_TARGET,
        "max_forward_streams_per_broker = 1\n",
    )
    .await;
    let echo = support::spawn_tcp_echo().await;
    let mut mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    let listen_endpoint = format!("127.0.0.1:{}", free_port());

    register(
        &mut mux,
        ForwardRole::Listen,
        ForwardProtocol::Tcp,
        listen_endpoint.clone(),
        echo.to_string(),
    )
    .await;

    mux.send_control(
        MessageKind::ForwardRegister,
        &ForwardRegister {
            forward_id: "fwd-over-quota".to_string(),
            role: ForwardRole::Listen,
            protocol: ForwardProtocol::Tcp,
            listen_endpoint: format!("127.0.0.1:{}", free_port()),
            connect_endpoint: echo.to_string(),
        },
    )
    .await;
    let ack: ForwardRegisterAck = mux.read_control(MessageKind::ForwardRegisterAck).await;
    let error = ack.error.expect("second forward should exceed quota");
    assert_eq!(error.code, "forward_limit_exceeded");
    assert_eq!(error.details["limit"], "broker");
    assert_eq!(error.details["resource"], "forward_streams");
}

#[tokio::test]
async fn listener_survives_a_broker_reconnect_within_the_grace_window() {
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let echo = support::spawn_tcp_echo().await;
    let registration = ForwardRegister {
        forward_id: "fwd-grace".to_string(),
        role: ForwardRole::Listen,
        protocol: ForwardProtocol::Tcp,
        listen_endpoint: "127.0.0.1:0".to_string(),
        connect_endpoint: echo.to_string(),
    };

    let bound = {
        let mut mux = support::mux_client::connect(fixture.addr, "broker-a").await;
        mux.send_control(MessageKind::ForwardRegister, &registration)
            .await;
        let ack: ForwardRegisterAck = mux.read_control(MessageKind::ForwardRegisterAck).await;
        assert!(ack.error.is_none(), "{:?}", ack.error);
        let bound = ack.listen_endpoint.expect("bound listen endpoint");
        drop(mux);
        bound
    };

    tokio::time::sleep(std::time::Duration::from_millis(200)).await;
    let probe = tokio::time::timeout(
        std::time::Duration::from_secs(1),
        TcpStream::connect(&bound),
    )
    .await
    .expect("listener should remain bound during the grace window")
    .expect("listener should accept a connection during the grace window");
    drop(probe);

    let mut mux = support::mux_client::connect(fixture.addr, "broker-a").await;
    mux.send_control(
        MessageKind::ForwardRegister,
        &ForwardRegister {
            listen_endpoint: bound.clone(),
            ..registration
        },
    )
    .await;
    let ack: ForwardRegisterAck = mux.read_control(MessageKind::ForwardRegisterAck).await;
    assert!(ack.error.is_none(), "{:?}", ack.error);
    assert_eq!(ack.listen_endpoint.as_deref(), Some(bound.as_str()));
}

#[tokio::test]
async fn udp_payload_is_delivered_only_after_a_complete_matching_frame() {
    use remote_exec_proto::wire_contract::DatagramHeader;
    use std::time::Duration;
    let fixture = spawn::spawn_daemon(DEFAULT_TEST_TARGET).await;
    let destination = UdpSocket::bind("127.0.0.1:0").await.unwrap();
    let mut mux = support::mux_client::connect(fixture.addr, "broker-fragments").await;
    register(
        &mut mux,
        ForwardRole::Connect,
        ForwardProtocol::Udp,
        "127.0.0.1:0".into(),
        destination.local_addr().unwrap().to_string(),
    )
    .await;
    let mut stream = mux.client.open_stream().await.unwrap();
    support::mux_client::write_fragmented_frame(
        &mut stream,
        MessageKind::ForwardDial,
        &ForwardDial {
            forward_id: "fwd-test".into(),
            stream_seq: 0,
            peer: "".into(),
        },
    )
    .await;
    let data = [b'x'; 130];
    support::mux_client::write_fragmented_frame(
        &mut stream,
        MessageKind::DatagramHeader,
        &DatagramHeader {
            peer: "peer-one".into(),
            length: data.len() as u32,
        },
    )
    .await;
    let payload = remote_exec_proto::envelope::encode_frame(MessageKind::RawData, &data).unwrap();
    stream
        .write_all(&payload[..payload.len() - 1])
        .await
        .unwrap();
    let mut received = [0u8; 256];
    assert!(
        tokio::time::timeout(
            Duration::from_millis(20),
            destination.recv_from(&mut received)
        )
        .await
        .is_err()
    );
    assert_eq!(mux.target_info().await.target, DEFAULT_TEST_TARGET);
    stream
        .write_all(&payload[payload.len() - 1..])
        .await
        .unwrap();
    let (length, _) =
        tokio::time::timeout(Duration::from_secs(5), destination.recv_from(&mut received))
            .await
            .unwrap()
            .unwrap();
    assert_eq!(&received[..length], &data);
    // A declared-length mismatch is a stream error, not a shorter UDP datagram.
    write_json(
        &mut stream,
        MessageKind::DatagramHeader,
        &DatagramHeader {
            peer: "peer-one".into(),
            length: 4,
        },
    )
    .await
    .unwrap();
    remote_exec_mux::write_frame(&mut stream, MessageKind::RawData, b"bad")
        .await
        .unwrap();
    assert!(
        tokio::time::timeout(Duration::from_secs(5), read_frame(&mut stream))
            .await
            .unwrap()
            .is_err()
    );
    assert!(
        tokio::time::timeout(
            Duration::from_millis(20),
            destination.recv_from(&mut received)
        )
        .await
        .is_err()
    );
    // The registration remains usable on a clean stream, including empty UDP.
    let mut resumed = mux.client.open_stream().await.unwrap();
    write_json(
        &mut resumed,
        MessageKind::ForwardDial,
        &ForwardDial {
            forward_id: "fwd-test".into(),
            stream_seq: 1,
            peer: "".into(),
        },
    )
    .await
    .unwrap();
    write_json(
        &mut resumed,
        MessageKind::DatagramHeader,
        &DatagramHeader {
            peer: "peer-one".into(),
            length: 0,
        },
    )
    .await
    .unwrap();
    remote_exec_mux::write_frame(&mut resumed, MessageKind::RawData, b"")
        .await
        .unwrap();
    let (length, _) =
        tokio::time::timeout(Duration::from_secs(5), destination.recv_from(&mut received))
            .await
            .unwrap()
            .unwrap();
    assert_eq!(length, 0);
    assert_eq!(mux.target_info().await.target, DEFAULT_TEST_TARGET);
}
