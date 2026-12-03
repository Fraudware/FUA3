/* Test of runtime/achievements.c without the game: fake_launcher_win.py starts this with RL_SESSION set.
   It reads a story movie and decodes pictures (one event), reads the same movie again (no second event), reads a movie
   without decoding it later than 3 s (no event), and fires a co-op event. */
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include "rt.h"
#include "achievements.h"

void logf_(int lvl, const char* fmt, ...){ (void)lvl; va_list a; va_start(a,fmt); vprintf(fmt,a); va_end(a); fflush(stdout); }
u64 plat_ns(void){ LARGE_INTEGER f,c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c); return (u64)((double)c.QuadPart*1e9/(double)f.QuadPart); }
void pm_init(PMutex* m){ InitializeSRWLock(&m->l); }
void pm_lock(PMutex* m){ AcquireSRWLockExclusive(&m->l); }
void pm_unlock(PMutex* m){ ReleaseSRWLockExclusive(&m->l); }

int main(void){
  ach_init();
  ach_romfs_read("/MOVIE/DUMMY.mp4"); ach_movie_frame();          /* not a story movie */
  ach_romfs_read("MOVIE/EV_0101_05.mp4");
  for(int i=0;i<30;i++) ach_movie_frame();                         /* plays: one event */
  ach_romfs_read("MOVIE/EV_0101_05.mp4"); ach_movie_frame();      /* again: nothing new */
  ach_romfs_read("MOVIE/EV_0202_01.mp4"); Sleep(3200); ach_movie_frame();   /* read, but no pictures for 3 s */
  ach_romfs_read("UI/string/mes_eng.bin");
  ach_event("coop_pc_host");
  Sleep(300);
  return 0;
}
