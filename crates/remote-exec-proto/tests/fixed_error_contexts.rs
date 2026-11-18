use remote_exec_proto::{
    error::Error as DomainError,
    id_tlv::{
        extensions::ExtensionValue,
        value::{decode, encode},
    },
    rpc::RpcErrorCode,
    wire_contract::*,
};

fn base(code: RpcErrorCode) -> Error {
    Error {
        kind: code.kind().as_str().into(),
        code: code.wire_value().into(),
        message: "failure".into(),
        details: Default::default(),
        retryable: code.retryable(),
        retry_after_ms: None,
        target: None,
        instance_id: None,
        operation: None,
        request_id: None,
        system: None,
        quota: None,
        transfer: None,
        forward_cleanup: None,
    }
}
fn summary() -> ErrorSummary {
    DomainError::new(RpcErrorCode::RequestTimeout, "cleanup timed out").summary()
}
fn sample(name: &str) -> Error {
    match name {
        "system" => {
            let mut error = base(RpcErrorCode::PortInUse);
            error.system = Some(SystemContext {
                kind: "address_in_use".into(),
                os_code: Some(98),
                endpoint: Some("127.0.0.1:9".into()),
            });
            error
        }
        "quota" => {
            let mut error = base(RpcErrorCode::ExecSessionLimitExceeded);
            error.quota = Some(QuotaContext {
                scope: "broker".into(),
                resource: "sessions".into(),
                same_owner_sessions: Some(3),
            });
            error
        }
        "snapshot" => {
            let mut error = base(RpcErrorCode::TransferFailed);
            error.transfer = Some(TransferContext {
                outcome: TransferOutcome::Snapshot(TransferComplete {
                    entries: 1,
                    files: 1,
                    directories: 0,
                    bytes: 3,
                    destination_state: DestinationState::Partial,
                    committed_roots: vec!["a".into()],
                    warnings: vec![],
                }),
                cleanup_error: Some(summary()),
            });
            error
        }
        "unconfirmed" => {
            let mut error = base(RpcErrorCode::TransferFailed);
            error.transfer = Some(TransferContext {
                outcome: TransferOutcome::Unconfirmed(TransferUnconfirmed {}),
                cleanup_error: Some(summary()),
            });
            error
        }
        "forward" => {
            let mut error = base(RpcErrorCode::PortReadFailed);
            error.forward_cleanup = Some(ForwardCleanupContext {
                listen_endpoint: "127.0.0.1:1".into(),
                connect_endpoint: "127.0.0.1:2".into(),
                unconfirmed: vec![ForwardUnconfirmed {
                    side: "builder".into(),
                    roles: vec![ForwardRole::Listen, ForwardRole::Connect],
                    error: summary(),
                }],
            });
            error
        }
        _ => unreachable!(),
    }
}
#[test]
fn typed_families_match_shared_binary_vectors() {
    for line in include_str!("fixtures/fixed_error_context_vectors.txt").lines() {
        let mut parts = line.split_whitespace();
        let Some(name) = parts.next() else { continue };
        if name.starts_with('#') {
            continue;
        }
        let bytes: Vec<u8> = parts
            .map(|hex| u8::from_str_radix(hex, 16).unwrap())
            .collect();
        let mut expected = sample(name);
        expected.details.insert(
            "future",
            ExtensionValue::from_raw(200, &[0, 255, 17]).unwrap(),
        );
        assert_eq!(decode::<Error>(&bytes, 0).unwrap(), expected);
        assert_eq!(encode(&expected, 0).unwrap(), bytes);
        let domain = DomainError::from_wire(&expected);
        assert_eq!(Error::from(&domain), expected);
        assert_eq!(Error::from(domain.clone()), expected);
        assert_eq!(
            domain.details.get("future").unwrap().payload(),
            [0, 255, 17]
        );
        let public = serde_json::to_value(&domain).unwrap();
        assert!(
            public.get("system").is_none()
                && public.get("quota").is_none()
                && public.get("transfer").is_none()
                && public.get("forward_cleanup").is_none()
        );
        assert!(domain.details.get("partial").is_none() && domain.details.get("limit").is_none());
        match name {
            "system" => assert_eq!(public["details"]["address_in_use"], "127.0.0.1:9"),
            "quota" => {
                assert_eq!(public["details"]["limit"], "broker");
                assert!(public["details"].get("capacity").is_none());
            }
            "snapshot" => {
                assert_eq!(public["details"]["partial"]["bytes"], 3);
                assert_eq!(
                    public["details"]["cleanup_error"]["code"],
                    "request_timeout"
                );
            }
            "unconfirmed" => {
                assert_eq!(public["details"]["destination_outcome"], "unconfirmed");
                assert!(public["details"].get("partial").is_none());
                assert!(public["details"].get("bytes_copied").is_none());
            }
            "forward" => {
                assert_eq!(public["code"], "port_read_failed");
                assert_eq!(
                    public["details"]["cleanup"]["details"]["unconfirmed"][0]["error"]["code"],
                    "request_timeout"
                );
            }
            _ => unreachable!(),
        }
    }
}
#[test]
fn authoritative_outcome_and_opaque_code_have_one_representation() {
    let mut error = DomainError::unknown("future_failure", "remote error");
    assert!(error.details.get("raw_code").is_none());
    error
        .details
        .insert("partial", ExtensionValue::string("stale alias"));
    error = error.with_transfer_unconfirmed(Some(&DomainError::new(
        RpcErrorCode::RequestTimeout,
        "cleanup",
    )));
    let public = serde_json::to_value(&error).unwrap();
    assert_eq!(public["code"], "future_failure");
    assert!(public["details"].get("raw_code").is_none());
    assert!(public["details"].get("partial").is_none());
    let TransferOutcome::Snapshot(partial) = sample("snapshot").transfer.unwrap().outcome else {
        unreachable!()
    };
    error = error.with_transfer_snapshot(partial);
    assert!(matches!(
        error.transfer.as_ref().unwrap().outcome,
        TransferOutcome::Snapshot(_)
    ));
    assert!(error.transfer.as_ref().unwrap().cleanup_error.is_some());
    let public = serde_json::to_value(&error).unwrap();
    assert_eq!(public["details"]["partial"]["bytes"], 3);
    assert!(public["details"].get("destination_outcome").is_none());
}
