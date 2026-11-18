use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::generated::messages::{
    Message, Rpc, RpcOperation, RpcRequest, RpcResponse, TlvMessage, message, rpc,
};
use remote_exec_proto::rpc::{FileReadRequest, FileReadResponse};
use remote_exec_proto::wire_contract::{ExecControlResponse, ExecStop, ExecStopped};

fn payload_is<M: Message<Payload = T>, T>() {}
fn ordinary<M: TlvMessage>() {}

#[test]
fn descriptors_bind_the_declared_payload_and_allow_shared_types() {
    payload_is::<message::ExecOpened, ExecControlResponse>();
    payload_is::<message::ExecWriteResponse, ExecControlResponse>();
    payload_is::<message::FileReadRequest, FileReadRequest>();
    ordinary::<message::FileReadRequest>();
    // Release keeps its own stream owner, but its messages remain ordinary TLV.
    ordinary::<message::ExecRelease>();
    assert_eq!(message::ExecOpened::KIND, MessageKind::ExecOpened);
    assert_eq!(
        message::ExecWriteResponse::KIND,
        MessageKind::ExecWriteResponse
    );
}

#[test]
fn rpc_payloads_derive_from_the_message_descriptors() {
    fn file_read(request: RpcRequest<rpc::FileRead>) -> FileReadRequest {
        request
    }
    fn file_read_response(response: RpcResponse<rpc::FileRead>) -> FileReadResponse {
        response
    }
    fn stop(request: RpcRequest<rpc::ExecStop>) -> ExecStop {
        request
    }
    fn stopped(response: RpcResponse<rpc::ExecStop>) -> ExecStopped {
        response
    }
    let _ = (file_read, file_read_response, stop, stopped);
    assert_eq!(
        rpc::FileRead::OPERATION.request_kind(),
        message::FileReadRequest::KIND
    );
    assert_eq!(
        rpc::FileRead::OPERATION.response_kind(),
        message::FileReadResponse::KIND
    );
    assert_eq!(RpcOperation::from_request_kind(MessageKind::ExecOpen), None);
    assert_eq!(
        RpcOperation::from_request_kind(MessageKind::ExecRelease),
        None
    );
    assert_eq!(
        RpcOperation::from_request_kind(MessageKind::ExecStop),
        Some(RpcOperation::ExecStop)
    );
}
