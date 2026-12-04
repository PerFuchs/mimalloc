/* ----------------------------------------------------------------------------
Copyright (c) 2018-2026, Microsoft Research, Daan Leijen
This is free software; you can redistribute it and/or modify it under the
terms of the MIT license. A copy of the license can be found in the file
"LICENSE" at the root of this distribution.
-----------------------------------------------------------------------------*/
#pragma once
#ifndef MI_PROFILE_COMMIT_PROFILE_H
#define MI_PROFILE_COMMIT_PROFILE_H

#include "../types.h"
#include "../util/stats.h"

/* -----------------------------------------------------------
  Commit accounting for the `on_commit` profiler callback.

  Every change of the sub-process `committed` statistic is reported to the profilers
  of the sub-process, so that the accepted increases minus the decreases equal the
  change of the statistic since a profiler was attached. An increase is reported
  (`_mi_commit_acquire`) before the memory is made accessible and before any system call
  that maps or commits it, so a rejected increase can fail the allocation cleanly.
  A decrease (`_mi_commit_release`) is reported once the memory is no longer counted.

  An increase can only be vetoed if it is attributed to a heap (`heap != NULL`). Increases
  without a heap (like meta-data, or the OS memory for a new arena) are reported but
  cannot be refused. `subproc` can be NULL during bootstrap (when no profiler can be attached).
----------------------------------------------------------- */

// Call the `on_commit` callbacks of the profilers attached to `subproc` in slot order. If `can_veto` and a profiler
// rejects an increase, the profilers that accepted it are released again and we return `false`.
bool _mi_commit_notify(mi_subproc_t* subproc, mi_heap_t* heap, bool commit, size_t size, bool can_veto);

static inline bool mi_subproc_has_commit_profiler(mi_subproc_t* subproc) {
  if (subproc == NULL) return false;
  for (size_t i = 0; i < MI_PROFILERS_MAX; i++) {
    const mi_profiler_t* const profiler = mi_atomic_load_ptr_relaxed(mi_profiler_t, &subproc->profilers[i]);
    if (profiler != NULL && profiler->on_commit != NULL) return true;
  }
  return false;
}

// Report an increase of `committed` by `size` bytes before it happens. Returns `false` if it is vetoed (only if `heap != NULL`),
// in which case nothing must be changed: the caller undoes any claim and fails like out-of-memory.
// If it returns `true` the caller must either increase `committed` by `size`, or call `_mi_commit_release` to undo it.
static inline bool _mi_commit_acquire(mi_subproc_t* subproc, mi_heap_t* heap, size_t size) {
  if (size == 0 || !mi_subproc_has_commit_profiler(subproc)) return true;
  return _mi_commit_notify(subproc, heap, true, size, (heap != NULL));
}

// Report a decrease of `committed` by `size` bytes.
static inline void _mi_commit_release(mi_subproc_t* subproc, size_t size) {
  if (size == 0 || !mi_subproc_has_commit_profiler(subproc)) return;
  _mi_commit_notify(subproc, NULL, false, size, false);
}

// Decrease the `committed` statistic of a sub-process and report it.
static inline void mi_subproc_committed_decrease(mi_subproc_t* subproc, size_t size) {
  mi_subproc_stat_decrease(subproc, committed, size);
  _mi_commit_release(subproc, size);
}

#endif
