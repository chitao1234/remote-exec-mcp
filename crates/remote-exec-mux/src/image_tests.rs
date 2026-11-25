use super::*;
use crate::{Framed, FramedRead};
use remote_exec_proto::{error::Error, rpc::RpcErrorCode};
use tokio::io::{AsyncWriteExt, duplex};

#[tokio::test]
async fn image_requires_a_terminal_and_reports_failure_after_data() {
    for failure in [false, true] {
        let (writer, reader) = duplex(1024);
        let mut writer = Framed::new(writer);
        let mut reader = FramedRead::new(reader);
        let peer = async {
            crate::write_frame(&mut writer, MessageKind::RawData, b"partial")
                .await
                .unwrap();
            if failure {
                crate::write_error(
                    &mut writer,
                    &Error::new(RpcErrorCode::Internal, "").with_extension(
                        "offset",
                        remote_exec_proto::id_tlv::extensions::ExtensionValue::uint(7),
                    ),
                )
                .await
                .unwrap();
            }
            writer.shutdown().await.unwrap();
        };
        let (_, result) = tokio::join!(peer, read_image_response(&mut reader, 1024));
        if failure {
            assert!(matches!(result, Err(RpcError::Remote(error))
                if error.details.get("offset").and_then(|value| value.as_uint()) == Some(7)));
        } else {
            assert!(matches!(result, Err(RpcError::Transport(_))));
        }
    }
}

#[tokio::test]
async fn image_round_trip_uses_bounded_frames_and_one_final_result() {
    let (writer, reader) = duplex(4096);
    let mut writer = Framed::new(writer);
    let mut reader = FramedRead::new(reader);
    let original = vec![0xa5; 3 * 64 * 1024 + 17];
    let response = ImageReadResponse {
        mime_type: "image/png".into(),
        bytes: Binary(original.clone()),
        detail: Some("original".into()),
    };
    let (sent, received) = tokio::join!(
        write_image_response(&mut writer, response),
        read_image_response(&mut reader, original.len() as u64),
    );
    sent.unwrap();
    let received = received.unwrap();
    assert_eq!(received.bytes.0, original);
    assert_eq!(received.mime_type, "image/png");
    assert_eq!(received.detail.as_deref(), Some("original"));
}

#[tokio::test]
async fn image_checks_the_accumulated_limit_before_committing() {
    let (writer, reader) = duplex(1024);
    let mut writer = Framed::new(writer);
    let mut reader = FramedRead::new(reader);
    let peer = async {
        crate::write_frame(&mut writer, MessageKind::RawData, b"1234")
            .await
            .unwrap();
        crate::write_frame(&mut writer, MessageKind::RawData, b"5678")
            .await
            .unwrap();
    };
    let (_, result) = tokio::join!(peer, read_image_response(&mut reader, 7));
    assert!(matches!(result, Err(RpcError::Protocol(error)) if error.contains("limit")));
}
