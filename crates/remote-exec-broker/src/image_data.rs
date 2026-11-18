use bytes::Bytes;
use remote_exec_proto::generated::wire_tlv::ImageReadResponseView;
use remote_exec_proto::id_tlv::value::CodecError;

/// Broker-owned image bytes retain the received frame or local file allocation.
pub(crate) struct ImageData {
    pub(crate) mime_type: String,
    pub(crate) bytes: Bytes,
}

impl ImageData {
    pub(crate) fn decode(body: Bytes, minor: u16) -> Result<Self, CodecError> {
        let view = ImageReadResponseView::decode(&body, minor)?;
        Ok(Self {
            mime_type: view.mime_type.to_owned(),
            bytes: body.slice_ref(view.bytes),
        })
    }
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
    fn remote_image_retains_its_frame_slice_and_local_image_moves_its_allocation() {
        // Independent TLV: MIME field 3 and binary field 4, with a non-UTF8 byte.
        let frame = Bytes::from(vec![
            3, 7, b'i', b'm', b'a', b'g', b'e', b'/', b'x', 4, 2, 0, 255,
        ]);
        let payload = frame[11..].as_ptr();
        let image = ImageData::decode(frame, 0).unwrap();
        assert_eq!(image.bytes.as_ptr(), payload);
        assert_eq!(image.bytes, [0, 255][..]);
        assert_eq!(image.mime_type, "image/x");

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
