/* RecompLauncher achievements (Recomp Achievements library, runtime/rl_ach). Started outside RecompLauncher every
   call does nothing. Events are fire-and-forget: the launcher's hosted list decides which event earns which
   achievement, and keeps what was earned. */
#pragma once

void ach_init(void);                      /* once, after the RomFS is ready */
void ach_romfs_read(const char* relative);/* svc_fs.c: a RomFS file is being read (movies only matter) */
void ach_movie_frame(void);               /* host1x.c: a movie picture was decoded */
void ach_event(const char* name);         /* any other code event */
