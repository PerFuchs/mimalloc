/* ----------------------------------------------------------------------------
Copyright (c) 2026-2026, Microsoft Research, Daniel Schwartz-Narbonne, Daan Leijen
This is free software; you can redistribute it and/or modify it under the
terms of the MIT license. A copy of the license can be found in the file
"LICENSE" at the root of this distribution.
-----------------------------------------------------------------------------*/

// Tests for the mimalloc heap profiler (src/profile.c).

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>

#include "mimalloc.h"
#include "mimalloc-profile.h"
#include "mimalloc/decl.h"
#include "mimalloc/types.h"    // MI_PROFILERS_MAX
#include "testhelper.h"

// ---------------------------------------------------------------------------
// Shared callback state (not thread safe!)
// ---------------------------------------------------------------------------

typedef struct {
  mi_profiler_t profiler;
  uint64_t  alloc_count;
  uint64_t  free_count;
  size_t    last_size;
  uint64_t  last_upscaled;
  void*     last_ptr;
} my_profiler_t;

static inline my_profiler_t* downcast( mi_profiler_t* prof ) {
  return (my_profiler_t*)prof;
}

// We store ptr in user_data so on_free can verify the round-trip.

#define TEST_THRESHOLD (16 * 1024)

static mi_heap_t* observed_heap;
static uint64_t observed_heap_allocs;

static size_t mi_cdecl on_alloc(mi_profiler_t* profiler, mi_profiler_sample_data_t* data, void* ptr, size_t requested_size, size_t threshold, uint64_t bytes_since_last_sample, mi_heap_t* heap) {
  MI_UNUSED(threshold); MI_UNUSED(requested_size);
  if (heap == observed_heap) { observed_heap_allocs++; }
  my_profiler_t* prof = downcast(profiler);
  assert(bytes_since_last_sample >= requested_size);
  prof->alloc_count++;
  prof->last_ptr      = ptr;
  prof->last_size     = requested_size;
  prof->last_upscaled = bytes_since_last_sample;
  // store ptr to verify round-trip
  assert(data->user_data_size >= sizeof(void*));
  assert(data->user_data_size >= prof->profiler.sample_data_size);
  data->user_data[0] = ptr;
  return TEST_THRESHOLD;
}

static void mi_cdecl on_free(mi_profiler_t* profiler, mi_profiler_sample_data_t* data, void* ptr, mi_heap_t* heap) {
  MI_UNUSED(heap); MI_UNUSED_RELEASE(data); MI_UNUSED_RELEASE(ptr);
  my_profiler_t* prof = downcast(profiler);
  prof->free_count++;
  // verify the user_data round-trip
  assert(data->user_data[0] == ptr);
}

static my_profiler_t my_profiler = {
  { // profiler_t
    MI_PROFILE_VERSION,
    "test",          // name
    NULL,            // reserved
    sizeof(void*),   // needed sample data size
    0,               // initial sample rate (default)
    true,            // fixed sample rate (deterministic)
    &on_alloc,
    &on_free,
    NULL,            // on_realloc
    NULL,            // on_snapshot
    NULL, NULL,      // reserved
  },
  0, 0, 0, 0, NULL
};




// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

// Force at least one sample by allocating well over the threshold.
// (with MI_SAMPLE==1 allocations are counted in batches of up to a page, e.g. 219 KiB in secure mode on 32-bit)
static void allocate_past_threshold(void) {
  size_t total = 0;
  while (total < TEST_THRESHOLD * 128) {
    void* p = mi_malloc(4096);
    mi_free(p);
    total += 4096;
    // mi_collect()
  }
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#if MI_GUARDED >= 2
static void test_profiler_restart_with_guarded_sampling(void) {
  CHECK_BODY("profiler: restart accounts for the shared guarded countdown") {
    mi_theap_t* theap = mi_theap_get_default();
    mi_theap_guarded_set_sample_rate(theap, 1024, 1);
    mi_theap_guarded_set_size_bound(theap, 0, SIZE_MAX);
    void* sampled = mi_malloc(1024 * 1024);
    // Let a guarded sample restart the shared countdown before restarting profiling.
    void* guarded = mi_malloc(64);
    mi_profiler_stop(&my_profiler.profiler);
    mi_profiler_start(&my_profiler.profiler);
    const uint64_t before = my_profiler.alloc_count;
    void* p = mi_malloc(4096);
    result = (sampled != NULL && guarded != NULL && p != NULL &&
              my_profiler.alloc_count == before + 1 &&
              my_profiler.last_size == 4096 && my_profiler.last_upscaled >= 4096);
    mi_free(p);
    mi_free(guarded);
    mi_free(sampled);
    mi_theap_guarded_set_sample_rate(theap, (size_t)mi_option_get(mi_option_guarded_sample_rate),
                                   (size_t)mi_option_get(mi_option_guarded_sample_seed));
    mi_theap_guarded_set_size_bound(theap, (size_t)mi_option_get(mi_option_guarded_min),
                                   (size_t)mi_option_get(mi_option_guarded_max));
  }
}
#endif

bool test_profiler_samples(void) {
  CHECK_BODY("profiler: on_alloc called after threshold") {
    uint64_t before = my_profiler.alloc_count;
    allocate_past_threshold();
    result = (my_profiler.alloc_count > before);
  }
  return true;
}

#define MAXLOOP 100000

bool test_profiler_record_fields(void) {
  CHECK_BODY("profiler: record ptr and size are non-zero") {
    uint64_t before = my_profiler.alloc_count;
    int count;
    for (count = 0; my_profiler.alloc_count == before && count < MAXLOOP; count++) {
      void* p = mi_malloc(1024);
      mi_free(p);
    }
    assert(count!=MAXLOOP);
    result = (my_profiler.last_ptr != NULL && my_profiler.last_size > 0 && my_profiler.last_upscaled > 0 && count!=MAXLOOP);
  }
  return true;
}

bool test_profiler_on_free_called(void) {
  CHECK_BODY("profiler: on_free called for sampled allocation") {
    uint64_t alloc_before = my_profiler.alloc_count;
    uint64_t free_before  = my_profiler.free_count;

    // Keep the pointer live until we confirm a sample was taken, then free it.
    void* sampled = NULL;
    int count;
    for (count = 0; my_profiler.alloc_count == alloc_before && count < MAXLOOP; count++) {
      if (sampled) { mi_free(sampled); }
      sampled = mi_malloc(1024);
    }
    // At this point my_profiler.last_ptr is the sampled pointer.
    // Free it and check on_free fires.
    void* expected = my_profiler.last_ptr;
    mi_free(expected);
    sampled = NULL;
    assert(count!=MAXLOOP);
    result = (my_profiler.free_count > free_before && count!=MAXLOOP);
  }
  return true;
}

bool test_profiler_upscaled_at_least_size(void) {
  CHECK_BODY("profiler: upscaled_size >= size") {
    uint64_t before = my_profiler.alloc_count;
    int count;
    for (count = 0; my_profiler.alloc_count == before && count < MAXLOOP; count++) {
      void* p = mi_malloc(256);
      mi_free(p);
    }
    assert(count!=MAXLOOP);
    result = (my_profiler.last_upscaled >= my_profiler.last_size && count!=MAXLOOP);
  }
  return true;
}

bool test_profiler_free_count_le_alloc_count(void) {
  CHECK_BODY("profiler: on_free never called more times than on_alloc") {
    // Free can only fire for sampled allocations, so free_count <= alloc_count
    // must hold at all times.
    allocate_past_threshold();
    result = (my_profiler.free_count <= my_profiler.alloc_count);
  }
  return true;
}

static my_profiler_t my_profiler2 = {
  { MI_PROFILE_VERSION, "test2", NULL, sizeof(void*), 0, true, &on_alloc, &on_free, NULL, NULL, NULL, NULL },
  0, 0, 0, 0, NULL
};

// allocate until `prof` samples an allocation and return it (still live)
static void* allocate_sampled(my_profiler_t* prof) {
  const uint64_t before = prof->alloc_count;
  void* p = NULL;
  for (int count = 0; prof->alloc_count == before && count < MAXLOOP; count++) {
    mi_free(p);
    p = mi_malloc(1024);
  }
  return (prof->alloc_count == before ? NULL : p);
}

bool test_profiler_switch(void) {
  CHECK_BODY("profiler: on_free not called for allocations sampled before a re-attach or by another profiler") {
    void* p0 = allocate_sampled(&my_profiler);
    void* p1 = allocate_sampled(&my_profiler);
    void* p2 = allocate_sampled(&my_profiler);
    // pausing keeps passing earlier allocations to on_free
    mi_profiler_stop(&my_profiler.profiler);
    mi_profiler_start(&my_profiler.profiler);
    uint64_t free_before = my_profiler.free_count;
    mi_free(p0);
    const bool pause_ok = (p0 != NULL && my_profiler.free_count == free_before + 1);
    // re-attach: allocations sampled before are no longer passed to on_free
    mi_profile(NULL);
    mi_profile(&my_profiler.profiler);
    mi_profiler_start(&my_profiler.profiler);
    free_before = my_profiler.free_count;
    mi_free(p1);
    const bool restart_ok = (p1 != NULL && my_profiler.free_count == free_before);
    // switch to another profiler: allocations sampled by the previous profiler are not passed to on_free
    mi_profiler_stop(&my_profiler.profiler);
    mi_profile(NULL);
    mi_profile(&my_profiler2.profiler);
    mi_profiler_start(&my_profiler2.profiler);
    mi_free(p2);
    const bool switch_ok = (p2 != NULL && my_profiler2.free_count == 0 && my_profiler.free_count == free_before);
    // but allocations sampled by the new profiler are
    void* p3 = allocate_sampled(&my_profiler2);
    mi_free(p3);
    const bool new_ok = (p3 != NULL && my_profiler2.free_count == 1);
    mi_profiler_stop(&my_profiler2.profiler);
    mi_profile(NULL);
    result = (pause_ok && restart_ok && switch_ok && new_ok);
  }
  return true;
}


// ---------------------------------------------------------------------------
// main
// ---------------------------------------------------------------------------

static bool allocate_from_heap(mi_heap_t* heap) {
  for (size_t i = 0; i < 4096; i++) {
    void* p = mi_heap_malloc(heap, 1024 * 1024);
    if (p == NULL) return false;
    mi_free(p);
  }
  return true;
}

static void test_profiler_disabled_heap(void) {
  CHECK_BODY("profiler: disabled heap stays excluded after detach and reattach") {
    mi_heap_t* disabled = mi_heap_new();
    mi_heap_t* enabled = mi_heap_new();
    result = (disabled != NULL && enabled != NULL);
    if (result) {
      mi_heap_profile_disable(disabled);
      for (size_t i = 0; result && i < 2; i++) {
        result = mi_profile(&my_profiler.profiler);
        mi_profiler_start(&my_profiler.profiler);
        observed_heap = disabled;
        uint64_t before = observed_heap_allocs;
        result = allocate_from_heap(disabled) && observed_heap_allocs == before && result;
        observed_heap = enabled;
        before = observed_heap_allocs;
        result = allocate_from_heap(enabled) && observed_heap_allocs > before && result;
        mi_profiler_stop(&my_profiler.profiler);
        result = mi_profile(NULL) && result;
      }
    }
    if (disabled != NULL) { mi_heap_delete(disabled); }
    if (enabled != NULL) { mi_heap_delete(enabled); }
    observed_heap = NULL;
  }
}

static my_profiler_t my_profilers[MI_PROFILERS_MAX];

static void test_profiler_multiple(void) {
  #if MI_PROFILERS_MAX > 1
  CHECK_BODY("profiler: multiple profilers co-sample and can be detached separately") {
    mi_profile(NULL);
    my_profiler2.alloc_count = my_profiler2.free_count = 0;
    result = mi_profile(&my_profiler.profiler) && mi_profile(&my_profiler2.profiler) && !mi_profile(&my_profiler.profiler);
    // both start at a sample rate of 1 on the main theap and then use the same fixed rate, so they always co-sample
    mi_profiler_start(&my_profiler.profiler);
    mi_profiler_start(&my_profiler2.profiler);
    const uint64_t alloc_before = my_profiler.alloc_count;
    const uint64_t free_before = my_profiler.free_count;
    void* p = allocate_sampled(&my_profiler2);
    result = result && p != NULL && my_profiler.alloc_count == alloc_before + 1 && my_profiler.last_ptr == p && my_profiler2.last_ptr == p;
    mi_free(p);
    result = result && my_profiler.free_count == free_before + 1 && my_profiler2.free_count == 1;
    // after detaching the first profiler, only the second one keeps sampling
    result = mi_profile_detach(&my_profiler.profiler) && !mi_profile_detach(&my_profiler.profiler) && result;
    const uint64_t alloc_count = my_profiler.alloc_count;
    p = allocate_sampled(&my_profiler2);
    result = result && p != NULL && my_profiler.alloc_count == alloc_count;
    mi_free(p);
    result = result && my_profiler2.free_count == 2;
    mi_profiler_stop(&my_profiler.profiler);
    mi_profiler_stop(&my_profiler2.profiler);
    mi_profile(NULL);
  }
  #endif
  CHECK_BODY("profiler: at most MI_PROFILERS_MAX profilers can be attached") {
    for (size_t i = 0; i < MI_PROFILERS_MAX; i++) {
      my_profilers[i] = my_profiler2;
      result = mi_profile(&my_profilers[i].profiler) && result;
    }
    result = !mi_profile(&my_profiler.profiler) && result;
    result = mi_profile_detach(&my_profilers[0].profiler) && mi_profile(&my_profiler.profiler) && result;
    mi_profile(NULL);
  }
}

static void test_profiler_version(void) {
  CHECK_BODY("profiler: a profiler with another version is not attached") {
    static my_profiler_t old_profiler = { { 0 /* version */, NULL, NULL, sizeof(void*), 0, true, &on_alloc, &on_free, NULL, NULL, NULL, NULL }, 0, 0, 0, 0, NULL };
    result = !mi_profile(&old_profiler.profiler) && mi_profile(&my_profiler.profiler);
    mi_profile(NULL);
  }
}

// ---------------------------------------------------------------------------
// Page accounting with `on_page`
// ---------------------------------------------------------------------------

typedef struct page_profiler_s {
  mi_profiler_t profiler;
  bool   accept;
  size_t acquire_calls;
  size_t release_calls;
  size_t acquired_bytes;
  size_t released_bytes;
  size_t errors;            // releases beyond the acquired bytes
} page_profiler_t;

static bool mi_cdecl on_page(mi_profiler_t* profiler, mi_heap_t* heap, bool alloc, size_t bytes, size_t block_size) {
  MI_UNUSED(heap); MI_UNUSED(block_size);
  page_profiler_t* const pp = (page_profiler_t*)profiler;
  if (bytes == 0) { pp->errors++; }
  if (alloc) {
    pp->acquire_calls++;
    if (!pp->accept) return false;
    pp->acquired_bytes += bytes;
  }
  else {
    pp->release_calls++;
    pp->released_bytes += bytes;
    if (pp->released_bytes > pp->acquired_bytes) { pp->errors++; }
  }
  return true;
}

static void page_profiler_init(page_profiler_t* pp, bool accept) {
  static const mi_profiler_t page_only = { MI_PROFILE_VERSION, "page", NULL, 0, 0, false, NULL, NULL, NULL, NULL, &on_page, NULL };
  memset(pp, 0, sizeof(*pp));
  pp->profiler = page_only;
  pp->accept = accept;
}

static bool page_profiler_balanced(const page_profiler_t* pp) {
  return (pp->errors == 0 && pp->acquired_bytes == pp->released_bytes);
}

// A new heap with the page profiler attached.
static mi_heap_t* page_heap_new(page_profiler_t* pp) {
  mi_heap_t* const heap = mi_heap_new();
  if (heap == NULL) return NULL;
  if (!mi_heap_profile(heap, &pp->profiler)) {
    mi_heap_destroy(heap);
    return NULL;
  }
  return heap;
}

static void* page_heap_alloc(mi_heap_t* heap, size_t size, size_t alignment, bool zero) {
  return (alignment != 0 ? mi_heap_malloc_aligned(heap, size, alignment) : (zero ? mi_heap_zalloc(heap, size) : mi_heap_malloc(heap, size)));
}

// A vetoed page fails the allocation like out-of-memory; after accepting, the page is charged and released on destroy.
static bool test_page_veto(size_t size, size_t alignment, bool zero) {
  page_profiler_t pp;
  page_profiler_init(&pp, false);
  mi_heap_t* const heap = page_heap_new(&pp);
  if (heap == NULL) return false;
  errno = 0;
  void* p = page_heap_alloc(heap, size, alignment, zero);
  bool result = (p == NULL && errno == ENOMEM && pp.acquire_calls >= 1 && pp.acquired_bytes == 0 && pp.release_calls == 0);
  pp.accept = true;
  p = page_heap_alloc(heap, size, alignment, zero);
  result = result && p != NULL && pp.acquired_bytes > 0 && pp.release_calls == 0;
  if (p != NULL && alignment != 0) { result = result && ((uintptr_t)p % alignment == 0); }
  if (p != NULL && zero) {
    for (size_t i = 0; i < size; i++) { result = result && ((uint8_t*)p)[i] == 0; }
  }
  mi_free(p);
  mi_heap_destroy(heap);
  return (result && pp.release_calls >= 1 && page_profiler_balanced(&pp));
}

// Pages are also charged when arena allocation is disallowed (and pages come from the OS).
static bool test_page_disallow_arena_alloc(bool delete_heap) {
  const long disallow_arena_alloc = mi_option_get(mi_option_disallow_arena_alloc);
  mi_option_enable(mi_option_disallow_arena_alloc);
  page_profiler_t pp;
  page_profiler_init(&pp, true);
  mi_heap_t* const heap = page_heap_new(&pp);
  bool result = (heap != NULL);
  if (result) {
    void* small = mi_heap_malloc(heap, 37);
    void* large = mi_heap_malloc(heap, 8 * 1024 * 1024);
    result = (small != NULL && large != NULL && pp.acquire_calls >= 2 && pp.release_calls == 0);
    if (delete_heap) { mi_heap_delete(heap); } else { mi_heap_destroy(heap); }
    result = result && page_profiler_balanced(&pp);
    if (delete_heap) {
      // the pages moved to the main heap and are no longer reported to this profiler
      const size_t release_calls = pp.release_calls;
      mi_free(small);
      mi_free(large);
      mi_collect(true);
      result = result && pp.release_calls == release_calls;
    }
  }
  mi_option_set(mi_option_disallow_arena_alloc, disallow_arena_alloc);
  return (result && page_profiler_balanced(&pp));
}

// A page that is freed before the heap is destroyed is released once.
static bool test_page_release_before_destroy(void) {
  page_profiler_t pp;
  page_profiler_init(&pp, true);
  mi_heap_t* const heap = page_heap_new(&pp);
  if (heap == NULL) return false;
  void* p = mi_heap_malloc(heap, 8 * 1024 * 1024);
  mi_free(p);
  mi_heap_collect(heap, true);
  bool result = (p != NULL && pp.release_calls == 1 && page_profiler_balanced(&pp));
  mi_heap_destroy(heap);
  return (result && pp.release_calls == 1 && page_profiler_balanced(&pp));
}

// A deleted heap releases its pages while the blocks stay valid in the main heap.
static bool test_page_delete_releases(void) {
  page_profiler_t pp;
  page_profiler_init(&pp, true);
  mi_heap_t* const heap = page_heap_new(&pp);
  if (heap == NULL) return false;
  uint8_t* const p = (uint8_t*)mi_heap_malloc(heap, 64);
  if (p == NULL) { mi_heap_destroy(heap); return false; }
  *p = 42;
  mi_heap_delete(heap);
  bool result = (pp.release_calls == 1 && page_profiler_balanced(&pp) && *p == 42);
  mi_free(p);
  mi_collect(true);
  return (result && pp.release_calls == 1 && page_profiler_balanced(&pp));
}

typedef struct page_move_target_s {
  page_profiler_t   pp;
  const page_profiler_t* source;
  size_t            block_size;
  bool              acquired_before_release;
} page_move_target_t;

static bool mi_cdecl on_page_move_target(mi_profiler_t* profiler, mi_heap_t* heap, bool alloc, size_t bytes, size_t block_size) {
  page_move_target_t* const target = (page_move_target_t*)profiler;
  if (block_size != target->block_size) return true;  // the main heap also has pages that predate this profiler
  if (alloc) { target->acquired_before_release = (heap == mi_heap_main() && target->source->release_calls == 0); }
  return on_page(profiler, heap, alloc, bytes, block_size);
}

// A page that moves to a profiled heap is acquired by the destination before it is released by the source.
static bool test_page_move_to_profiled_heap(void) {
  page_profiler_t source;
  page_profiler_init(&source, true);
  mi_heap_t* const heap = page_heap_new(&source);
  if (heap == NULL) return false;
  uint8_t* const p = (uint8_t*)mi_heap_malloc(heap, 8 * 1024 * 1024);
  if (p == NULL) { mi_heap_destroy(heap); return false; }
  page_move_target_t target;
  page_profiler_init(&target.pp, true);
  target.pp.profiler.on_page = &on_page_move_target;
  target.source = &source;
  target.block_size = mi_allocated_size(p);
  target.acquired_before_release = false;
  if (!mi_heap_profile(mi_heap_main(), &target.pp.profiler)) { mi_heap_destroy(heap); return false; }
  *p = 42;
  mi_heap_delete(heap);
  const bool moved = (mi_heap_contains(mi_heap_main(), p) && *p == 42);
  mi_free(p);
  mi_collect(true);
  const bool detached = mi_heap_profile_detach(mi_heap_main(), &target.pp.profiler);
  return (moved && detached && target.acquired_before_release &&
          source.release_calls == 1 && page_profiler_balanced(&source) &&
          target.pp.acquire_calls == 1 && target.pp.release_calls == 1 && page_profiler_balanced(&target.pp) &&
          target.pp.released_bytes == source.released_bytes);
}

// An abandoned page is reclaimed by another thread without acquiring it again.
static mi_heap_t* page_reclaim_heap;

static bool page_abandon_worker(void) {
  mi_theap_guarded_set_sample_rate(mi_heap_theap(page_reclaim_heap), 0, 0);
  return (mi_heap_malloc(page_reclaim_heap, 37) != NULL);  // leave the block so the page is abandoned on thread exit
}

static bool page_reclaim_worker(void) {
  mi_theap_guarded_set_sample_rate(mi_heap_theap(page_reclaim_heap), 0, 0);
  void* const p = mi_heap_malloc(page_reclaim_heap, 37);
  mi_free(p);
  return (p != NULL);
}

static bool test_page_reclaim(void) {
  page_profiler_t pp;
  page_profiler_init(&pp, true);
  page_reclaim_heap = page_heap_new(&pp);
  if (page_reclaim_heap == NULL) return false;
  bool result = mi_run_on_thread(&page_abandon_worker) && pp.acquire_calls == 1;
  pp.accept = false;  // the reclaimed page needs no new acquisition
  result = result && mi_run_on_thread(&page_reclaim_worker) && pp.acquire_calls == 1 && pp.release_calls == 0;
  mi_heap_destroy(page_reclaim_heap);
  page_reclaim_heap = NULL;
  return (result && pp.release_calls == 1 && page_profiler_balanced(&pp));
}

// With two page profilers, a veto by either one fails the allocation and the other is released again.
static bool test_page_multiple_profilers(void) {
  #if MI_PROFILERS_MAX > 1
  page_profiler_t first;
  page_profiler_t second;
  page_profiler_init(&first, true);
  page_profiler_init(&second, false);
  mi_heap_t* const heap = page_heap_new(&first);
  if (heap == NULL) return false;
  if (!mi_heap_profile(heap, &second.profiler)) { mi_heap_destroy(heap); return false; }
  errno = 0;
  void* p = mi_heap_malloc(heap, 37);
  bool result = (p == NULL && errno == ENOMEM && second.acquire_calls >= 1 && second.acquired_bytes == 0);
  result = result && first.acquire_calls == second.acquire_calls && first.release_calls == first.acquire_calls && page_profiler_balanced(&first);
  second.accept = true;
  p = mi_heap_malloc(heap, 37);
  result = result && p != NULL && second.acquired_bytes > 0 && first.acquired_bytes - first.released_bytes == second.acquired_bytes;
  mi_free(p);
  mi_heap_destroy(heap);
  return (result && page_profiler_balanced(&first) && page_profiler_balanced(&second));
  #else
  return true;
  #endif
}

// A started profiler with only `on_page` does not cause any sampling.
static bool test_page_only_no_sampling(void) {
  page_profiler_t pp;
  page_profiler_init(&pp, true);
  mi_heap_t* const heap = page_heap_new(&pp);
  if (heap == NULL) return false;
  mi_profiler_start(&pp.profiler);
  bool result = true;
  for (size_t i = 0; result && i < 1000; i++) {
    void* const p = mi_heap_malloc(heap, 64 * 1024);
    result = (p != NULL);
    mi_free(p);
  }
  // check only the sampling state of our slot, as other profilers may be inherited from the subprocess
  mi_theap_t* const theap = mi_heap_theap(heap);
  bool found = false;
  for (size_t i = 0; i < MI_PROFILERS_MAX; i++) {
    if (heap->profilers[i] == &pp.profiler) { found = true; result = result && theap->profilers[i].sample_rate == 0; }
  }
  result = result && found;
  mi_profiler_stop(&pp.profiler);
  mi_heap_destroy(heap);
  return (result && page_profiler_balanced(&pp));
}

static void test_page_profiler(void) {
  CHECK("page profiler: veto tiny", test_page_veto(1, 0, false));
  CHECK("page profiler: veto small", test_page_veto(37, 0, false));
  CHECK("page profiler: veto 8KiB", test_page_veto(8192, 0, false));
  CHECK("page profiler: veto 64KiB", test_page_veto(65536, 0, false));
  CHECK("page profiler: veto 1MiB", test_page_veto(1024 * 1024, 0, false));
  CHECK("page profiler: veto 8MiB", test_page_veto(8 * 1024 * 1024, 0, false));
  CHECK("page profiler: veto aligned", test_page_veto(97, 1024 * 1024, false));
  CHECK("page profiler: veto zero", test_page_veto(128, 0, true));
  CHECK("page profiler: veto OS page", test_page_veto(mi_arena_max_object_size() + 1024 * 1024, 0, false));
  CHECK("page profiler: disallow arena alloc, destroy", test_page_disallow_arena_alloc(false));
  CHECK("page profiler: disallow arena alloc, delete", test_page_disallow_arena_alloc(true));
  CHECK("page profiler: release before destroy", test_page_release_before_destroy());
  CHECK("page profiler: delete releases pages", test_page_delete_releases());
  CHECK("page profiler: move to a profiled heap", test_page_move_to_profiled_heap());
  CHECK_THREADS("page profiler: reclaim does not acquire again", test_page_reclaim());
  CHECK("page profiler: veto by one of two profilers", test_page_multiple_profilers());
  CHECK("page profiler: page-only profiler does not sample", test_page_only_no_sampling());
}

// ---------------------------------------------------------------------------
// Commit accounting with `on_commit` (single threaded; the profiler is attached to the main sub-process)
// ---------------------------------------------------------------------------

typedef struct commit_profiler_s {
  mi_profiler_t profiler;
  int64_t balance;          // accepted increases minus decreases since attach
  int64_t limit;            // veto an increase for a heap if the balance would exceed this
  bool    deny_all;         // veto every increase for a heap
  size_t  increases;
  size_t  decreases;
  size_t  vetoes;
  size_t  errors;           // zero sized calls, or a veto without a heap
  size_t  heapless_increases;
  size_t  last_heapless;    // size of the last heap-less increase that no decrease matched yet
  size_t  early_big_decreases;  // decreases of at least 32 MiB that were not preceded by a heap-less increase of that size
} commit_profiler_t;

static bool mi_cdecl on_commit(mi_profiler_t* profiler, mi_heap_t* heap, bool commit, size_t size) {
  commit_profiler_t* const cp = (commit_profiler_t*)profiler;
  if (size == 0) { cp->errors++; }
  if (!commit) {
    cp->balance -= (int64_t)size;
    if (size == cp->last_heapless) { cp->last_heapless = 0; }
    else if (size >= 32 * 1024 * 1024) { cp->early_big_decreases++; }
    cp->decreases++;
    return true;
  }
  if (heap != NULL && (cp->deny_all || cp->balance + (int64_t)size > cp->limit)) {
    cp->vetoes++;
    return false;
  }
  if (heap == NULL) { cp->heapless_increases++; cp->last_heapless = size; }
  cp->balance += (int64_t)size;
  cp->increases++;
  return true;
}

static void commit_profiler_init(commit_profiler_t* cp) {
  static const mi_profiler_t commit_only = { MI_PROFILE_VERSION, "commit", NULL, 0, 0, false, NULL, NULL, NULL, NULL, NULL, &on_commit };
  memset(cp, 0, sizeof(*cp));
  cp->profiler = commit_only;
  cp->limit = INT64_MAX;
}

// The `committed` statistic of the main sub-process (`mi_process_info` clamps it at zero, and it can be temporarily negative as
// memory that was allocated before it was observed can be released early with `MIMALLOC_PURGE_DELAY=0`).
static int64_t committed_now(void) {
  return mi_heap_main()->subproc->stats.committed.current;
}

// The change of the `committed` statistic since the profiler was attached must be the balance.
typedef struct commit_check_s {
  commit_profiler_t cp;
  int64_t base;
} commit_check_t;

static bool commit_check_attach(commit_check_t* cc) {
  commit_profiler_init(&cc->cp);
  if (!mi_profile(&cc->cp.profiler)) return false;
  cc->base = committed_now();
  return true;
}

static bool commit_check_balanced(const commit_check_t* cc) {
  return (cc->cp.errors == 0 && cc->cp.balance == committed_now() - cc->base);
}

static bool test_commit_balance(void) {
  commit_check_t cc;
  if (!commit_check_attach(&cc)) return false;
  mi_heap_t* const heap = mi_heap_new();
  bool result = (heap != NULL);
  if (result) {
    void* ptrs[16];
    size_t n = 0;
    const size_t sizes[] = { 1, 37, 8192, 65536, 1024 * 1024, 8 * 1024 * 1024 };
    for (size_t i = 0; i < sizeof(sizes)/sizeof(sizes[0]); i++) { ptrs[n++] = mi_heap_malloc(heap, sizes[i]); }
    ptrs[n++] = mi_heap_malloc_aligned(heap, 97, 1024 * 1024);
    ptrs[n++] = mi_heap_zalloc(heap, 128);
    ptrs[n++] = mi_heap_malloc(heap, mi_arena_max_object_size() + 1024 * 1024);
    for (size_t i = 0; i < n; i++) { result = result && ptrs[i] != NULL; }
    result = result && cc.cp.increases > 0 && commit_check_balanced(&cc);
    for (size_t i = 0; i < n; i++) { mi_free(ptrs[i]); }
    result = result && commit_check_balanced(&cc);
    mi_heap_destroy(heap);
    mi_collect(true);
    result = result && commit_check_balanced(&cc);
  }
  mi_profile_detach(&cc.cp.profiler);
  return (result && cc.cp.vetoes == 0);
}

// A vetoed commit fails the allocation like out-of-memory and leaves everything unchanged.
static bool test_commit_veto(size_t size, size_t alignment, bool disallow_arena) {
  const long disallow_arena_alloc = mi_option_get(mi_option_disallow_arena_alloc);
  if (disallow_arena) { mi_option_enable(mi_option_disallow_arena_alloc); }
  commit_check_t cc;
  bool result = commit_check_attach(&cc);
  mi_heap_t* const heap = mi_heap_new();
  result = result && (heap != NULL);
  if (result) {
    cc.cp.deny_all = true;
    const int64_t before = committed_now();
    errno = 0;
    void* p = (alignment != 0 ? mi_heap_malloc_aligned(heap, size, alignment) : mi_heap_malloc(heap, size));
    // memory that was committed (and touched) before can be used without a new commit
    if (p == NULL) {
      result = result && errno == ENOMEM && cc.cp.vetoes >= 1 && committed_now() == before && commit_check_balanced(&cc);
    }
    else {
      mi_free(p);
    }
    cc.cp.deny_all = false;
    p = (alignment != 0 ? mi_heap_malloc_aligned(heap, size, alignment) : mi_heap_malloc(heap, size));
    result = result && p != NULL && commit_check_balanced(&cc);
    if (p != NULL && alignment != 0) { result = result && ((uintptr_t)p % alignment == 0); }
    mi_free(p);
    mi_heap_destroy(heap);
    mi_collect(true);
    result = result && commit_check_balanced(&cc);
  }
  mi_profile_detach(&cc.cp.profiler);
  mi_option_set(mi_option_disallow_arena_alloc, disallow_arena_alloc);
  return result;
}

// The memory that is allocated from the OS directly can be refused and is never committed.
static bool test_commit_veto_os_page(void) {
  commit_check_t cc;
  bool result = commit_check_attach(&cc);
  mi_heap_t* const heap = mi_heap_new();
  result = result && (heap != NULL);
  if (result) {
    const size_t size = mi_arena_max_object_size() + 1024 * 1024;
    cc.cp.deny_all = true;
    const int64_t before = committed_now();
    errno = 0;
    void* p = mi_heap_malloc(heap, size);
    result = result && p == NULL && errno == ENOMEM && cc.cp.vetoes >= 1 && committed_now() == before && commit_check_balanced(&cc);
    p = mi_heap_malloc_aligned(heap, 97, 16 * 1024 * 1024);
    result = result && p == NULL && committed_now() == before && commit_check_balanced(&cc);
    cc.cp.deny_all = false;
    p = mi_heap_malloc(heap, size);
    result = result && p != NULL && cc.cp.balance > 0 && commit_check_balanced(&cc);
    mi_free(p);
    mi_heap_destroy(heap);
    result = result && commit_check_balanced(&cc);
  }
  mi_profile_detach(&cc.cp.profiler);
  return result;
}

// With a limit, allocations fail once the limit is reached (even after the arenas are filled) and work again if the limit is raised.
static bool test_commit_limit(void) {
  commit_check_t cc;
  bool result = commit_check_attach(&cc);
  mi_heap_t* const heap = mi_heap_new();
  result = result && (heap != NULL);
  void* ptrs[256];
  size_t n = 0;
  if (result) {
    const int64_t limit = cc.cp.balance + 48 * 1024 * 1024;
    cc.cp.limit = limit;
    bool failed_alloc = false;
    for (; n < sizeof(ptrs)/sizeof(ptrs[0]); n++) {
      errno = 0;
      ptrs[n] = mi_heap_malloc(heap, 1024 * 1024);
      if (ptrs[n] == NULL) { failed_alloc = true; result = result && errno == ENOMEM; break; }
      memset(ptrs[n], 1, 1024 * 1024);
    }
    result = result && failed_alloc && cc.cp.vetoes >= 1 && cc.cp.balance <= limit && commit_check_balanced(&cc);
    cc.cp.limit = INT64_MAX;
    void* const p = mi_heap_malloc(heap, 1024 * 1024);
    result = result && p != NULL;
    mi_free(p);
    for (size_t i = 0; i < n; i++) { mi_free(ptrs[i]); }
    mi_heap_destroy(heap);
    mi_collect(true);
    result = result && commit_check_balanced(&cc);
  }
  mi_profile_detach(&cc.cp.profiler);
  return result;
}

// A veto by a later profiler releases the profilers that accepted the commit before.
static bool test_commit_multiple_profilers(void) {
  #if MI_PROFILERS_MAX > 2
  commit_check_t first;
  commit_check_t second;
  bool result = commit_check_attach(&first);
  commit_profiler_init(&second.cp);
  second.cp.profiler.name = "commit2";
  result = result && mi_profile(&second.cp.profiler);
  second.base = committed_now();
  mi_heap_t* const heap = mi_heap_new();
  result = result && (heap != NULL);
  if (result) {
    second.cp.deny_all = true;
    const size_t size = mi_arena_max_object_size() + 1024 * 1024;
    const int64_t before = committed_now();
    errno = 0;
    void* p = mi_heap_malloc(heap, size);
    result = result && p == NULL && errno == ENOMEM && second.cp.vetoes >= 1 && committed_now() == before;
    // the first profiler accepted but was released again
    result = result && first.cp.increases >= 1 && first.cp.decreases >= 1 && first.cp.balance == second.cp.balance && first.cp.balance == committed_now() - first.base;
    second.cp.deny_all = false;
    p = mi_heap_malloc(heap, size);
    result = result && p != NULL && first.cp.balance == second.cp.balance && commit_check_balanced(&first);
    mi_free(p);
    mi_heap_destroy(heap);
    mi_collect(true);
    result = result && first.cp.balance == second.cp.balance && commit_check_balanced(&first);
  }
  mi_profile_detach(&second.cp.profiler);
  mi_profile_detach(&first.cp.profiler);
  return (result && first.cp.errors == 0 && second.cp.errors == 0);
  #else
  return true;
  #endif
}

// A heap that is destroyed in another thread than where it was used is still balanced.
static bool test_commit_free_in_other_heap(void) {
  commit_check_t cc;
  bool result = commit_check_attach(&cc);
  if (result) {
    mi_heap_t* const heap = mi_heap_new();
    result = (heap != NULL);
    void* p = (heap != NULL ? mi_heap_malloc(heap, 8 * 1024 * 1024) : NULL);
    result = result && p != NULL;
    mi_heap_delete(heap);   // the page moves to the main heap
    result = result && commit_check_balanced(&cc);
    mi_free(p);
    mi_collect(true);
    result = result && commit_check_balanced(&cc);
  }
  mi_profile_detach(&cc.cp.profiler);
  return result;
}

// Reserving a new arena on a system with overcommit compensates the reservation that the OS allocation reports as an increase. The decrease
// must come after that increase, otherwise the profilers would see a counter below the true value in between (a concurrent commit could be accepted against it).
static bool test_commit_arena_reserve_no_dip(void) {
  const long arena_reserve = mi_option_get(mi_option_arena_reserve);
  const long eager_commit = mi_option_get(mi_option_arena_eager_commit);
  mi_option_set(mi_option_arena_reserve, 64 * 1024);  // 64 MiB (in KiB) for the new arenas
  mi_option_set(mi_option_arena_eager_commit, 1);     // commit arenas eagerly, which is adjusted on systems with overcommit
  commit_check_t cc;
  bool result = commit_check_attach(&cc);
  mi_heap_t* const heap = mi_heap_new();
  result = result && (heap != NULL);
  void* ptrs[512];
  size_t n = 0;
  if (result) {
    // enough to fill the initial arena (which has a default reserve of 1 GiB or more) and reserve more arenas
    for (; n < sizeof(ptrs)/sizeof(ptrs[0]); n++) {
      ptrs[n] = mi_heap_malloc(heap, 8 * 1024 * 1024);
      if (ptrs[n] == NULL) { result = false; break; }
    }
    result = result && cc.cp.heapless_increases > 0 && cc.cp.early_big_decreases == 0 && commit_check_balanced(&cc);
    for (size_t i = 0; i < n; i++) { mi_free(ptrs[i]); }
    mi_heap_destroy(heap);
    mi_collect(true);
    result = result && commit_check_balanced(&cc);
  }
  mi_profile_detach(&cc.cp.profiler);
  mi_option_set(mi_option_arena_reserve, arena_reserve);
  mi_option_set(mi_option_arena_eager_commit, eager_commit);
  return result;
}

static void test_commit_profiler(void) {
  CHECK("commit profiler: balance", test_commit_balance());
  CHECK("commit profiler: veto tiny", test_commit_veto(1, 0, false));
  CHECK("commit profiler: veto small", test_commit_veto(37, 0, false));
  CHECK("commit profiler: veto 64KiB", test_commit_veto(65536, 0, false));
  CHECK("commit profiler: veto 1MiB", test_commit_veto(1024 * 1024, 0, false));
  CHECK("commit profiler: veto 8MiB", test_commit_veto(8 * 1024 * 1024, 0, false));
  CHECK("commit profiler: veto aligned", test_commit_veto(97, 1024 * 1024, false));
  CHECK("commit profiler: veto small, no arenas", test_commit_veto(37, 0, true));
  CHECK("commit profiler: veto 8MiB, no arenas", test_commit_veto(8 * 1024 * 1024, 0, true));
  CHECK("commit profiler: veto OS page", test_commit_veto_os_page());
  CHECK("commit profiler: limit", test_commit_limit());
  CHECK("commit profiler: veto by one of two profilers", test_commit_multiple_profilers());
  CHECK("commit profiler: heap delete", test_commit_free_in_other_heap());
  CHECK("commit profiler: arena reservation does not dip", test_commit_arena_reserve_no_dip());
}

int main(void) {
  mi_profile(&my_profiler.profiler);
  mi_profiler_start(&my_profiler.profiler);

  #if MI_GUARDED >= 2
  test_profiler_restart_with_guarded_sampling();
  #endif
  test_profiler_upscaled_at_least_size();
  test_profiler_samples();
  test_profiler_record_fields();
  test_profiler_on_free_called();
  test_profiler_free_count_le_alloc_count();
  test_profiler_switch();
  test_profiler_disabled_heap();
  test_profiler_multiple();
  test_profiler_version();
  test_page_profiler();
  test_commit_profiler();

  return print_test_summary();
}
