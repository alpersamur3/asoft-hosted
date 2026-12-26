// SPDX-License-Identifier: MIT
//! The bridge's texture and sampler indices (metal2vulkan-rt's "Set 1 and index grants": the
//! consumer numbers every texture and sampler a shader reaches). The whole of each class is granted
//! once per device; indices are handed out in turn and given back at a release, and a constexpr
//! sampler keeps one index per state words while a pipeline state numbers it.

use metal2vulkan_runtime as rt;
use std::collections::HashMap;
use std::sync::Mutex;

pub struct Indices {
    inner: Mutex<Inner>,
    _grants: Vec<rt::IndexGrant>,
}

struct Inner {
    next: [u32; 2],
    free: [Vec<u32>; 2],
    constexprs: HashMap<[u64; 2], u32>,
}

fn slot(class: rt::IndexClass) -> usize {
    match class {
        rt::IndexClass::Texture => 0,
        _ => 1,
    }
}

impl Indices {
    /// Grants the whole of both classes on `device`.
    pub fn grant(device: &rt::Device) -> Result<Indices, rt::Error> {
        let mut grants = Vec::new();
        for class in [rt::IndexClass::Texture, rt::IndexClass::Sampler] {
            let range = class.range();
            grants.push(device.grant_indices(class, range.start, range.end - range.start)?);
        }
        Ok(Indices {
            inner: Mutex::new(Inner {
                next: [rt::IndexClass::Texture.range().start, rt::IndexClass::Sampler.range().start],
                free: [Vec::new(), Vec::new()],
                constexprs: HashMap::new(),
            }),
            _grants: grants,
        })
    }

    fn take_locked(inner: &mut Inner, class: rt::IndexClass) -> Option<u32> {
        let s = slot(class);
        if let Some(index) = inner.free[s].pop() {
            return Some(index);
        }
        let index = inner.next[s];
        if !class.range().contains(&index) {
            return None;
        }
        inner.next[s] += 1;
        Some(index)
    }

    /// An index of `class` no live object holds, or `None` once all are held.
    pub fn take(&self, class: rt::IndexClass) -> Option<u32> {
        let mut inner = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        Self::take_locked(&mut inner, class)
    }

    /// Gives an index back once its object's release went to the runtime.
    pub fn give(&self, class: rt::IndexClass, index: u32) {
        let mut inner = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        inner.free[slot(class)].push(index);
    }

    /// The `sampler_ids` answer of a pipeline state's making: one index per constexpr sampler's
    /// state words, the same each time; 0 for the read and write samplers, which take none.
    pub fn sampler_ids(&self, samplers: &[rt::NumberedSampler]) -> Result<Vec<u32>, rt::Error> {
        let mut out = Vec::with_capacity(samplers.len());
        let mut inner = self.inner.lock().unwrap_or_else(|p| p.into_inner());
        for sampler in samplers {
            out.push(match sampler {
                rt::NumberedSampler::Constexpr(words) => match inner.constexprs.get(words).copied() {
                    Some(index) => index,
                    None => match Self::take_locked(&mut inner, rt::IndexClass::Sampler) {
                        Some(index) => {
                            inner.constexprs.insert(*words, index);
                            index
                        }
                        None => 0,
                    },
                },
                _ => 0,
            });
        }
        Ok(out)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;

    fn test_indices() -> Indices {
        Indices {
            inner: Mutex::new(Inner {
                next: [rt::IndexClass::Texture.range().start, rt::IndexClass::Sampler.range().start],
                free: [Vec::new(), Vec::new()],
                constexprs: HashMap::new(),
            }),
            _grants: Vec::new(),
        }
    }

    #[test]
    fn sampler_ids_is_atomic_under_concurrent_compiles() {
        let indices = Arc::new(test_indices());
        let words = [0x1122_3344_5566_7788u64, 0x99aa_bbcc_ddee_ff00u64];
        let threads: Vec<_> = (0..8)
            .map(|_| {
                let indices = Arc::clone(&indices);
                std::thread::spawn(move || indices.sampler_ids(&[rt::NumberedSampler::Constexpr(words)]).unwrap()[0])
            })
            .collect();
        let ids: Vec<u32> = threads.into_iter().map(|t| t.join().unwrap()).collect();
        assert!(ids.iter().all(|&id| id == ids[0] && id == rt::IndexClass::Sampler.range().start));
        // Only one index was allocated (no leaked duplicate index).
        let inner = indices.inner.lock().unwrap();
        assert_eq!(inner.next[1], rt::IndexClass::Sampler.range().start + 1);
    }

    #[test]
    fn sampler_ids_exhaustion_does_not_cache_zero() {
        let indices = test_indices();
        let end = rt::IndexClass::Sampler.range().end;
        indices.inner.lock().unwrap().next[1] = end;
        let words = [42u64, 7u64];
        assert_eq!(indices.sampler_ids(&[rt::NumberedSampler::Constexpr(words)]).unwrap(), vec![0]);
        assert!(!indices.inner.lock().unwrap().constexprs.contains_key(&words));
        // Once a sampler index is returned, a retry gets the real index instead of a cached 0.
        indices.give(rt::IndexClass::Sampler, end - 1);
        assert_eq!(indices.sampler_ids(&[rt::NumberedSampler::Constexpr(words)]).unwrap(), vec![end - 1]);
    }
}
