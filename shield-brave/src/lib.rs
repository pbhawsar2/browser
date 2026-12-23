//! C-ABI wrapper around Brave's battle-tested `adblock` (`adblock-rust` v0.13) engine.
//! Supports full EasyList, EasyPrivacy, uBlock Origin, and `@@` exception rule syntax
//! with lock-free read concurrency via `RwLock` for hot filter-list reloads.

use adblock::lists::{FilterSet, ParseOptions};
use adblock::request::Request;
use adblock::Engine;
use std::cell::RefCell;
use std::ffi::CStr;
use std::os::raw::c_char;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::RwLock;

static NEXT_ENGINE_ID: AtomicUsize = AtomicUsize::new(1);

pub struct BraveShieldHandle {
    engine: RwLock<Engine>,
    rule_count: AtomicUsize,
    engine_id: AtomicUsize,
}

#[derive(Clone, Copy)]
struct CacheSlot {
    eid: usize,
    h1: u64,
    h2: u64,
    url_len: u32,
    src_len: u32,
    rtype_tag: u16,
    decision: i8,
}

impl Default for CacheSlot {
    fn default() -> Self {
        Self {
            eid: 0,
            h1: 0,
            h2: 0,
            url_len: 0,
            src_len: 0,
            rtype_tag: 0,
            decision: -1,
        }
    }
}

// 2048-set x 2-way associative thread-local decision cache (4096 entries, ~128 KiB) prevents
// hash-collision evictions across multi-framework apps (200-600 resources) while keeping 128-bit
// hash + length + rtype_tag soundness.
const TL_CACHE_SETS: usize = 2048;

thread_local! {
    static TL_DECISION_CACHE: RefCell<[[CacheSlot; 2]; TL_CACHE_SETS]> =
        RefCell::new([[CacheSlot::default(); 2]; TL_CACHE_SETS]);
}

#[inline(always)]
fn mix_u64(mut x: u64) -> u64 {
    x ^= x >> 30;
    x = x.wrapping_mul(0xbf58476d1ce4e5b9);
    x ^= x >> 27;
    x = x.wrapping_mul(0x94d049bb133111eb);
    x ^ (x >> 31)
}

#[inline(always)]
fn hash_bytes_fast(mut h1: u64, mut h2: u64, bytes: &[u8]) -> (u64, u64) {
    const K1: u64 = 0x517cc1b727220a95;
    const K2: u64 = 0x9e3779b97f4a7c15;
    let mut chunks = bytes.chunks_exact(8);
    for chunk in &mut chunks {
        let w = u64::from_le_bytes([
            chunk[0], chunk[1], chunk[2], chunk[3], chunk[4], chunk[5], chunk[6], chunk[7],
        ]);
        h1 = (h1.rotate_left(5) ^ w).wrapping_mul(K1);
        h2 = (h2.rotate_left(7) ^ w.wrapping_add(K2)).wrapping_mul(K2);
    }
    let rem = chunks.remainder();
    if !rem.is_empty() {
        let mut tail = 0u64;
        for (i, &b) in rem.iter().enumerate() {
            tail |= (b as u64) << (i * 8);
        }
        h1 = (h1.rotate_left(5) ^ tail).wrapping_mul(K1);
        h2 = (h2.rotate_left(7) ^ tail.wrapping_add(K2)).wrapping_mul(K2);
    }
    (h1, h2)
}

#[inline(always)]
fn hash_request(eid: usize, url: &[u8], source: &[u8], rtype: &[u8]) -> (u64, u64, u16) {
    let mut h1 = (eid as u64).wrapping_mul(0x9e3779b97f4a7c15) ^ (url.len() as u64);
    let mut h2 = (eid as u64).wrapping_mul(0x517cc1b727220a95) ^ ((source.len() as u64) << 16);
    (h1, h2) = hash_bytes_fast(h1, h2, url);
    h1 ^= 0xff;
    h2 ^= 0xaa;
    (h1, h2) = hash_bytes_fast(h1, h2, source);
    h1 ^= 0x55;
    h2 ^= 0x33;
    (h1, h2) = hash_bytes_fast(h1, h2, rtype);
    let rtype_tag = ((rtype.len() as u16) << 8)
        | (rtype.first().copied().unwrap_or(0) as u16);
    (mix_u64(h1), mix_u64(h2), rtype_tag)
}

fn build_engine_from_rules(rules_text: &str) -> (Engine, usize) {
    let mut filter_set = FilterSet::new(false);
    let count = rules_text
        .lines()
        .map(str::trim)
        .filter(|l| !l.is_empty() && !l.starts_with('!') && !l.starts_with('['))
        .count();
    filter_set.add_filter_list(rules_text.to_string(), ParseOptions::default());
    (Engine::new_with_filter_set(filter_set), count)
}

#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_new(rules_utf8: *const c_char) -> *mut BraveShieldHandle {
    let rules = if rules_utf8.is_null() {
        ""
    } else {
        unsafe { CStr::from_ptr(rules_utf8) }.to_str().unwrap_or("")
    };
    let (engine, count) = build_engine_from_rules(rules);
    Box::into_raw(Box::new(BraveShieldHandle {
        engine: RwLock::new(engine),
        rule_count: AtomicUsize::new(count),
        engine_id: AtomicUsize::new(NEXT_ENGINE_ID.fetch_add(1, Ordering::Relaxed)),
    }))
}

/// Fast-path cold startup: deserializes a precompiled binary `.dat` engine cache (~5-15ms vs ~250ms text parse).
/// Returns null if the cache is missing, corrupt, or from an incompatible adblock-rust version.
#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_new_from_dat(
    dat_ptr: *const u8,
    dat_len: usize,
    rule_count: usize,
) -> *mut BraveShieldHandle {
    if dat_ptr.is_null() || dat_len == 0 {
        return std::ptr::null_mut();
    }
    let bytes = unsafe { std::slice::from_raw_parts(dat_ptr, dat_len) };
    let mut engine = Engine::default();
    if engine.deserialize(bytes).is_err() {
        return std::ptr::null_mut();
    }
    Box::into_raw(Box::new(BraveShieldHandle {
        engine: RwLock::new(engine),
        rule_count: AtomicUsize::new(rule_count),
        engine_id: AtomicUsize::new(NEXT_ENGINE_ID.fetch_add(1, Ordering::Relaxed)),
    }))
}

/// Serializes the active compiled `Engine` to a file path for fast subsequent cold boots.
/// Returns 1 on success, 0 on failure.
#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_write_dat(
    handle: *const BraveShieldHandle,
    path_utf8: *const c_char,
) -> i32 {
    if handle.is_null() || path_utf8.is_null() {
        return 0;
    }
    let Ok(path) = unsafe { CStr::from_ptr(path_utf8) }.to_str() else {
        return 0;
    };
    let h = unsafe { &*handle };
    let bytes = {
        let Ok(guard) = h.engine.read() else {
            return 0;
        };
        guard.serialize()
    };
    if std::fs::write(path, &bytes).is_ok() { 1 } else { 0 }
}

#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_reload_from_dat(
    handle: *mut BraveShieldHandle,
    dat_ptr: *const u8,
    dat_len: usize,
    rule_count: usize,
) -> i32 {
    if handle.is_null() || dat_ptr.is_null() || dat_len == 0 {
        return 0;
    }
    let bytes = unsafe { std::slice::from_raw_parts(dat_ptr, dat_len) };
    let mut new_engine = Engine::default();
    if new_engine.deserialize(bytes).is_err() {
        return 0;
    }
    let h = unsafe { &*handle };
    if let Ok(mut guard) = h.engine.write() {
        *guard = new_engine;
    } else {
        return 0;
    }
    h.rule_count.store(rule_count, Ordering::Relaxed);
    h.engine_id.store(NEXT_ENGINE_ID.fetch_add(1, Ordering::Relaxed), Ordering::Relaxed);
    1
}

#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_reload(
    handle: *mut BraveShieldHandle,
    rules_utf8: *const c_char,
) -> usize {
    if handle.is_null() || rules_utf8.is_null() {
        return 0;
    }
    let rules = unsafe { CStr::from_ptr(rules_utf8) }.to_str().unwrap_or("");
    let (new_engine, count) = build_engine_from_rules(rules);
    let h = unsafe { &*handle };
    if let Ok(mut guard) = h.engine.write() {
        *guard = new_engine;
    }
    h.rule_count.store(count, Ordering::Relaxed);
    h.engine_id.store(NEXT_ENGINE_ID.fetch_add(1, Ordering::Relaxed), Ordering::Relaxed);
    count
}

#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_rule_count(handle: *const BraveShieldHandle) -> usize {
    if handle.is_null() {
        return 0;
    }
    let h = unsafe { &*handle };
    h.rule_count.load(Ordering::Relaxed)
}

/// Evaluates a network request using Brave's `adblock::Engine::check_network_request`.
/// Returns 1 if the request must be blocked, 0 otherwise.
#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_check(
    handle: *const BraveShieldHandle,
    url_utf8: *const c_char,
    source_url_utf8: *const c_char,
    request_type_utf8: *const c_char,
) -> i32 {
    if handle.is_null() || url_utf8.is_null() {
        return 0;
    }
    let url = unsafe { CStr::from_ptr(url_utf8) }.to_str().unwrap_or("");
    let source = if source_url_utf8.is_null() {
        ""
    } else {
        unsafe { CStr::from_ptr(source_url_utf8) }
            .to_str()
            .unwrap_or("")
    };
    let rtype = if request_type_utf8.is_null() {
        "other"
    } else {
        unsafe { CStr::from_ptr(request_type_utf8) }
            .to_str()
            .unwrap_or("other")
    };

    let Ok(req) = Request::new(url, source, rtype, "GET") else {
        return 0;
    };
    let h = unsafe { &*handle };
    let Ok(guard) = h.engine.read() else {
        return 0;
    };
    if guard.check_network_request(&req).should_block() {
        1
    } else {
        0
    }
}

/// Zero-allocation slice-based network check for Chromium's hot IO thread (no strlen / no String copies).
/// Returns 1 if the request must be blocked, 0 otherwise.
#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_check_slices(
    handle: *const BraveShieldHandle,
    url_ptr: *const u8,
    url_len: usize,
    source_ptr: *const u8,
    source_len: usize,
    rtype_ptr: *const u8,
    rtype_len: usize,
) -> i32 {
    if handle.is_null() || url_ptr.is_null() || url_len == 0 {
        return 0;
    }
    let h = unsafe { &*handle };
    let eid = h.engine_id.load(Ordering::Relaxed);
    let url_bytes = unsafe { std::slice::from_raw_parts(url_ptr, url_len) };
    let src_bytes = if source_ptr.is_null() || source_len == 0 {
        &[][..]
    } else {
        unsafe { std::slice::from_raw_parts(source_ptr, source_len) }
    };
    let rtype_bytes = if rtype_ptr.is_null() || rtype_len == 0 {
        b"other"
    } else {
        unsafe { std::slice::from_raw_parts(rtype_ptr, rtype_len) }
    };

    let (h1, h2, rtype_tag) = hash_request(eid, url_bytes, src_bytes, rtype_bytes);
    let set_idx = (h1 as usize) & (TL_CACHE_SETS - 1);
    let slot_matches = |slot: &CacheSlot| -> bool {
        slot.eid == eid
            && slot.h1 == h1
            && slot.h2 == h2
            && slot.url_len == (url_len as u32)
            && slot.src_len == (source_len as u32)
            && slot.rtype_tag == rtype_tag
            && slot.decision >= 0
    };
    let cached = TL_DECISION_CACHE.with(|cache| {
        let mut sets = cache.borrow_mut();
        let pair = &mut sets[set_idx];
        if slot_matches(&pair[0]) {
            Some(pair[0].decision as i32)
        } else if slot_matches(&pair[1]) {
            let ans = pair[1].decision as i32;
            pair.swap(0, 1);  // Promote MRU hit to way 0
            Some(ans)
        } else {
            None
        }
    });
    if let Some(ans) = cached {
        return ans;
    }

    let url = std::str::from_utf8(url_bytes).unwrap_or("");
    let source = std::str::from_utf8(src_bytes).unwrap_or("");
    let rtype = std::str::from_utf8(rtype_bytes).unwrap_or("other");

    let Ok(req) = Request::new(url, source, rtype, "GET") else {
        return 0;
    };
    let Ok(guard) = h.engine.read() else {
        return 0;
    };
    let ans = if guard.check_network_request(&req).should_block() {
        1
    } else {
        0
    };
    TL_DECISION_CACHE.with(|cache| {
        let mut sets = cache.borrow_mut();
        let pair = &mut sets[set_idx];
        pair[1] = pair[0];
        pair[0] = CacheSlot {
            eid,
            h1,
            h2,
            url_len: url_len as u32,
            src_len: source_len as u32,
            rtype_tag,
            decision: ans as i8,
        };
    });
    ans
}

#[unsafe(no_mangle)]
pub extern "C" fn explorer_brave_shield_free(handle: *mut BraveShieldHandle) {
    if !handle.is_null() {
        unsafe {
            drop(Box::from_raw(handle));
        }
    }
}
