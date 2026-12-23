#pragma once
typedef int _lock_t;
static inline void _lock_acquire(_lock_t *l) { (void)l; }
static inline void _lock_release(_lock_t *l) { (void)l; }
static inline void _lock_close(_lock_t *l) { (void)l; }
