use std::sync::OnceLock;

use image::codecs::png::{CompressionType, FilterType, PngEncoder};
use image::{ExtendedColorType, ImageEncoder};

/// A real PNG with incompressible pixels, larger than the ordinary 8 MiB RPC
/// envelope while remaining well below the image dimension and byte limits.
pub fn large_png() -> &'static [u8] {
    static PNG: OnceLock<Vec<u8>> = OnceLock::new();
    PNG.get_or_init(|| {
        let mut pixels = vec![0u8; 1600 * 1600 * 4];
        let mut random = 0x93a1_7d2bu32;
        for pixel in pixels.chunks_exact_mut(4) {
            random ^= random << 13;
            random ^= random >> 17;
            random ^= random << 5;
            pixel.copy_from_slice(&random.to_le_bytes());
        }
        let png = encode_png(&pixels, 1600, 1600, ExtendedColorType::Rgba8);
        assert!(png.len() > 8 * 1024 * 1024);
        assert!(png.len() < 16 * 1024 * 1024);
        png
    })
}

/// Preserve a valid PNG and append uninterpreted bytes after IEND. This keeps
/// exact encoded-file boundaries independent of compression implementation.
pub fn png_at_file_size(bytes: usize) -> Vec<u8> {
    let mut png = large_png().to_vec();
    assert!(png.len() <= bytes);
    png.resize(bytes, 0);
    png
}

/// Highly compressible pixel data exercises image dimensions independently of
/// encoded-file size, without allocating four bytes for every source pixel.
pub fn blank_png(width: u32, height: u32) -> Vec<u8> {
    let pixels = vec![0; width as usize * height as usize];
    encode_png(&pixels, width, height, ExtendedColorType::L8)
}

fn encode_png(pixels: &[u8], width: u32, height: u32, color: ExtendedColorType) -> Vec<u8> {
    let mut png = Vec::new();
    PngEncoder::new_with_quality(&mut png, CompressionType::Fast, FilterType::NoFilter)
        .write_image(pixels, width, height, color)
        .unwrap();
    png
}
