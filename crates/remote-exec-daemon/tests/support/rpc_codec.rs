//! Test fixture adapter: production RPC codecs remain typed and DOM-free.
use remote_exec_mux::RpcOperation;
use remote_exec_proto::generated::contract::MessageKind;
use remote_exec_proto::id_tlv::value::{self, Value};
use serde::{Serialize, de::DeserializeOwned};

pub fn encode_request<T: Serialize>(kind: MessageKind, request: &T) -> Vec<u8> {
    fn encode<T: DeserializeOwned + Value>(value: serde_json::Value) -> Vec<u8> {
        value::encode(&serde_json::from_value::<T>(value).unwrap(), 0).unwrap()
    }
    let json = serde_json::to_value(request).unwrap();
    use remote_exec_proto::rpc::*;
    match kind {
        MessageKind::PatchApplyRequest => encode::<PatchApplyRequest>(json),
        MessageKind::ImageReadRequest => encode::<ImageReadRequest>(json),
        MessageKind::FileReadRequest => encode::<FileReadRequest>(json),
        MessageKind::FileWriteRequest => encode::<FileWriteRequest>(json),
        MessageKind::FileEditRequest => encode::<FileEditRequest>(json),
        _ => serde_json::to_vec(request).unwrap(),
    }
}

pub async fn read_response_json<T: DeserializeOwned>(
    stream: &mut remote_exec_mux::MuxStream,
    operation: RpcOperation,
) -> Result<T, remote_exec_mux::RpcError> {
    let body = remote_exec_mux::read_response(stream, operation).await?;
    fn decode<T: Value + Serialize>(
        body: &[u8],
    ) -> Result<serde_json::Value, remote_exec_mux::RpcError> {
        let value: T = value::decode(body, 0)
            .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()))?;
        serde_json::to_value(value)
            .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()))
    }
    use remote_exec_proto::rpc::*;
    let result = match operation {
        RpcOperation::PatchApply => decode::<PatchApplyResponse>(&body)?,
        RpcOperation::ImageRead => decode::<ImageReadResponse>(&body)?,
        RpcOperation::FileRead => decode::<FileReadResponse>(&body)?,
        RpcOperation::FileWrite => decode::<FileWriteResponse>(&body)?,
        RpcOperation::FileEdit => decode::<FileEditResponse>(&body)?,
        _ => serde_json::from_slice(&body)
            .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()))?,
    };
    serde_json::from_value(result)
        .map_err(|error| remote_exec_mux::RpcError::Protocol(error.to_string()))
}
