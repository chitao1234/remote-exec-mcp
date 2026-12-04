use remote_exec_proto::{
    error::Error as DomainError,
    id_tlv::{
        extensions::ExtensionValue,
        value::{decode, encode},
    },
    rpc::RpcErrorCode,
    transfer::{TransferFailure, TransferReply},
    wire_contract::*,
};

fn base(code: RpcErrorCode) -> ErrorReply {
    ErrorReply {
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
        transfer_result: None,
    }
}

#[test]
fn legacy_error_context_vectors_keep_the_cause_and_transfer_outcome() {
    for line in include_str!("fixtures/fixed_error_context_vectors.txt").lines() {
        let mut parts = line.split_whitespace();
        let Some(name) = parts.next() else { continue };
        if name.starts_with('#') {
            continue;
        }
        let bytes: Vec<u8> = parts
            .map(|hex| u8::from_str_radix(hex, 16).unwrap())
            .collect();
        let mut expected = match name {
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
                error.transfer_result = Some(TransferResult {
                    outcome: TransferOutcome::Snapshot(partial_snapshot()),
                });
                error
            }
            "unconfirmed" => {
                let mut error = base(RpcErrorCode::TransferFailed);
                error.transfer_result = Some(TransferResult {
                    outcome: TransferOutcome::Unconfirmed(TransferUnconfirmed {}),
                });
                error
            }
            "forward" => base(RpcErrorCode::PortReadFailed),
            _ => unreachable!(),
        };
        expected.details.insert(
            "future",
            ExtensionValue::from_raw(200, &[0, 255, 17]).unwrap(),
        );
        let decoded = decode::<ErrorReply>(&bytes, 0).unwrap();
        assert_eq!(decoded, expected, "error vector {name}");
        let reencoded = encode(&decoded, 0).unwrap();
        if matches!(name, "system" | "quota") {
            assert_eq!(reencoded, bytes);
        } else {
            assert!(reencoded.len() < bytes.len(), "obsolete context for {name}");
        }
        match TransferReply::decode(&bytes, 0).unwrap() {
            TransferReply::Failure(failure) => {
                assert_eq!(
                    failure.destination,
                    expected.transfer_result.unwrap().outcome
                );
                assert!(failure.cleanup_error.is_none());
            }
            TransferReply::Error(cause) => {
                assert!(expected.transfer_result.is_none());
                assert_eq!(ErrorReply::from(cause), expected);
            }
        }
    }
}

fn partial_snapshot() -> TransferComplete {
    TransferComplete {
        entries: 1,
        files: 1,
        directories: 0,
        bytes: 3,
        destination_state: DestinationState::Partial,
        committed_roots: vec!["a".into()],
        warnings: vec![],
    }
}

#[test]
fn transfer_decoder_separates_transfer_result_from_error() {
    let cause = DomainError::unknown("future_failure", "remote error");
    let snapshot = partial_snapshot();
    let failure = TransferFailure::with_snapshot(cause.clone(), snapshot.clone());
    let encoded_error = failure.into_error_reply();
    assert!(encoded_error.transfer_result.is_some());

    let bytes = encode(&encoded_error, 0).unwrap();
    let TransferReply::Failure(failure) = TransferReply::decode(&bytes, 0).unwrap() else {
        panic!("transfer result should be separated as a transfer failure");
    };
    assert_eq!(failure.cause, cause);
    assert_eq!(failure.destination, TransferOutcome::Snapshot(snapshot));
    assert!(failure.cleanup_error.is_none());
    assert!(
        failure
            .cause
            .public_details()
            .get("transfer_result")
            .is_none()
    );
}
