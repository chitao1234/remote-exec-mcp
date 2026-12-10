//! Observe decoder allocations, including rejection before the first element.
//! The wire byte limit alone does not bound the backing size of decoded values.

use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::Cell;

use remote_exec_proto::id_tlv::extensions::{ExtensionValue, Extensions, MAP};
use remote_exec_proto::id_tlv::value::{CodecError, decode, encode};
use remote_exec_proto::id_tlv::write_uvarint;

thread_local! {
    static LARGEST_ALLOCATION: Cell<Option<usize>> = const { Cell::new(None) };
}

struct ObservedAllocator;

fn record(size: usize) {
    let _ = LARGEST_ALLOCATION.try_with(|largest| {
        if let Some(previous) = largest.get() {
            largest.set(Some(previous.max(size)));
        }
    });
}

unsafe impl GlobalAlloc for ObservedAllocator {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        record(layout.size());
        unsafe { System.alloc(layout) }
    }

    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        record(layout.size());
        unsafe { System.alloc_zeroed(layout) }
    }

    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        record(new_size);
        unsafe { System.realloc(ptr, layout, new_size) }
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        unsafe { System.dealloc(ptr, layout) }
    }
}

#[global_allocator]
static ALLOCATOR: ObservedAllocator = ObservedAllocator;

fn measure<T>(read: impl FnOnce() -> T) -> (T, usize) {
    struct Reset;
    impl Drop for Reset {
        fn drop(&mut self) {
            LARGEST_ALLOCATION.set(None);
        }
    }
    assert_eq!(LARGEST_ALLOCATION.replace(Some(0)), None);
    let _reset = Reset;
    let value = read();
    let largest = LARGEST_ALLOCATION.get().unwrap();
    (value, largest)
}

#[test]
fn invalid_first_element_does_not_preallocate_the_declared_decoded_array() {
    let count = 65_536;
    let mut bytes = Vec::new();
    write_uvarint(&mut bytes, count);
    // Each zero is a legal element length, so the count framing is plausible,
    // but an empty element cannot decode as [u8; 64].
    bytes.resize(bytes.len() + count as usize, 0);
    let (result, largest) = measure(|| decode::<Vec<[u8; 64]>>(&bytes, 0));
    assert_eq!(result.unwrap_err(), CodecError::InvalidValue);
    assert!(
        largest <= 128 * 1024,
        "invalid first element caused a {largest}-byte allocation"
    );
}

#[test]
fn valid_arrays_grow_beyond_the_initial_reservation_without_truncation() {
    let expected: Vec<[u8; 64]> = (0..8192).map(|index| [index as u8; 64]).collect();
    let bytes = encode(&expected, 0).unwrap();
    let (actual, largest) = measure(|| decode::<Vec<[u8; 64]>>(&bytes, 0));
    assert_eq!(actual.unwrap(), expected);
    assert!(largest > 128 * 1024);
}

#[test]
fn malformed_extension_map_does_not_reserve_all_declared_entries() {
    let count = 65_536;
    let mut bytes = Vec::new();
    write_uvarint(&mut bytes, count);
    // The first key is invalid UTF-8. Leave enough bytes for the count's
    // minimum framing so rejection exercises entry parsing, not count bounds.
    let prefix = bytes.len();
    bytes.resize(prefix + count as usize * 3, 0);
    bytes[prefix] = 1;
    bytes[prefix + 1] = 0xff;
    let (result, largest) = measure(|| ExtensionValue::from_raw(MAP, &bytes));
    assert_eq!(result.unwrap_err(), CodecError::InvalidValue);
    assert!(
        largest <= 256 * 1024,
        "invalid map key caused a {largest}-byte allocation"
    );
}

#[test]
fn extension_map_decoding_keeps_large_valid_maps() {
    let mut expected = Extensions::new();
    for index in 0..8192 {
        expected.insert(format!("key-{index:05}"), ExtensionValue::null());
    }
    let bytes = encode(&expected, 0).unwrap();
    let canonical = ExtensionValue::from_raw(MAP, &bytes).unwrap();
    assert_eq!(canonical, ExtensionValue::map(&expected).unwrap());
    assert_eq!(decode::<Extensions>(&bytes, 0).unwrap(), expected);
}
