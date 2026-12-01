/* SwitchRecomp - Copyright 2026 MZ Labs. Apache-2.0. */
#pragma once
#include <windows.h>
typedef SRWLOCK LasMutex;
#define LAS_MUTEX_INITIALIZER SRWLOCK_INIT
static inline void las_mutex_lock(LasMutex* m){AcquireSRWLockExclusive(m);}
static inline void las_mutex_unlock(LasMutex* m){ReleaseSRWLockExclusive(m);}
