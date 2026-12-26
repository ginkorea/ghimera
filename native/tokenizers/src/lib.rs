//! Private C ABI. The C++ caller owns all buffers and releases the tokenizer once.
use std::{
    panic::{catch_unwind, AssertUnwindSafe},
    ptr, slice, str,
};
use tokenizers::Tokenizer;

unsafe fn text<'a>(ptr: *const u8, size: usize) -> Option<&'a str> {
    str::from_utf8(slice::from_raw_parts(ptr, size)).ok()
}

/// # Safety
/// `data` and `pad` must be non-null and readable for their indicated byte
/// lengths for this call. Release a non-null result once with `ghn_tokenizer_close`.
#[no_mangle]
pub unsafe extern "C" fn ghn_tokenizer_open(
    data: *const u8,
    size: usize,
    pad: *const u8,
    pad_len: usize,
    pad_id: u32,
) -> *mut Tokenizer {
    catch_unwind(|| {
        tokenizers::utils::parallelism::set_parallelism(false);
        let mut tokenizer = Tokenizer::from_bytes(slice::from_raw_parts(data, size)).ok()?;
        if let tokenizers::models::ModelWrapper::BPE(model) = tokenizer.get_model() {
            if model.dropout.unwrap_or(0.) != 0. {
                return None;
            }
        }
        tokenizer.with_truncation(None).ok()?;
        tokenizer.with_padding(None);
        if tokenizer.token_to_id(text(pad, pad_len)?)? != pad_id {
            return None;
        }
        Some(Box::into_raw(Box::new(tokenizer)))
    })
    .ok()
    .flatten()
    .unwrap_or(ptr::null_mut())
}

/// # Safety
/// Keep the non-null handle from `ghn_tokenizer_open` alive for this call.
#[no_mangle]
pub unsafe extern "C" fn ghn_tokenizer_max_id(model: *const Tokenizer) -> u32 {
    catch_unwind(AssertUnwindSafe(|| {
        (*model)
            .get_vocab(true)
            .into_values()
            .max()
            .unwrap_or(u32::MAX)
    }))
    .unwrap_or(u32::MAX)
}

/// # Safety
/// Pass a live, non-null handle from `ghn_tokenizer_open` exactly once,
/// after every reader has finished using it.
#[no_mangle]
pub unsafe extern "C" fn ghn_tokenizer_close(model: *mut Tokenizer) {
    drop(Box::from_raw(model));
}

/// # Safety
/// Keep the open handle and both non-null input slices valid for this call.
/// Provide two disjoint, aligned output buffers, each exclusively writable
/// for `capacity` elements of type `i64`.
#[no_mangle]
pub unsafe extern "C" fn ghn_tokenizer_pair(
    model: *const Tokenizer,
    a: *const u8,
    na: usize,
    b: *const u8,
    nb: usize,
    ids: *mut i64,
    types: *mut i64,
    capacity: usize,
) -> usize {
    catch_unwind(AssertUnwindSafe(|| {
        let pair = (*model).encode((text(a, na)?, text(b, nb)?), true).ok()?;
        let n = pair.len();
        if n == 0
            || n > capacity
            || !pair.get_overflowing().is_empty()
            || pair.get_type_ids().len() != n
            || pair.get_attention_mask().iter().any(|&v| v != 1)
        {
            return None;
        }
        for i in 0..n {
            *ids.add(i) = i64::from(pair.get_ids()[i]);
            *types.add(i) = i64::from(pair.get_type_ids()[i]);
        }
        Some(n)
    }))
    .ok()
    .flatten()
    .unwrap_or(0)
}
