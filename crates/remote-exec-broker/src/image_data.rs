use bytes::Bytes;

/// Broker-owned image bytes retain the received frame or local file allocation.
pub(crate) struct ImageData {
    pub(crate) mime_type: String,
    pub(crate) bytes: Bytes,
}

impl From<remote_exec_proto::rpc::ImageReadResponse> for ImageData {
    fn from(response: remote_exec_proto::rpc::ImageReadResponse) -> Self {
        Self {
            mime_type: response.mime_type,
            bytes: response.bytes.0.into(),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use remote_exec_proto::id_tlv::value::Binary;
    use remote_exec_proto::rpc::ImageReadResponse;

    #[test]
    fn image_moves_its_received_or_local_allocation() {
        let bytes = vec![17; 128 * 1024];
        let payload = bytes.as_ptr();
        let image = ImageData::from(ImageReadResponse {
            mime_type: "image/png".into(),
            bytes: Binary(bytes),
            detail: None,
        });
        assert_eq!(image.bytes.as_ptr(), payload);
        assert_eq!(image.bytes.len(), 128 * 1024);
    }
}
