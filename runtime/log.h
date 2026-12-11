// The log: one file for each session in the data folder's logs/ (runtime/log.c)
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

// This session's log in dir (the data folder's logs/), the newest 10 kept: from here on stderr (and stdout, when
// nothing else takes it) goes through the log's writer. A process started in this one's place (plat_exec) goes on in
// the same file. Returns 0 when it's on; else stderr stays as it was given.
int log_start(const char *dir);
const char *log_path(void);  // this session's file, or "" (no log)
const char *log_dir(void);   // the folder of the logs, or "" (no log)
// Where the lines also go (what stderr was before): 0 nowhere, 1 a terminal / console, 2 a file or a pipe
int log_tee_kind(void);
void log_start_lines(void);  // the [start] line: how it was started, the build, this session's log
// The end of the session: the [exit] line with its length (once), every line in the file. how: "the window was
// closed"; log_exit_reason sets it for the exit() that follows (the atexit handlers' log_finish uses it).
void log_exit_reason(const char *how);
void log_finish(const char *how);
// A crash report begins / ends: every line so far is in the file when it returns (a writer that doesn't answer: the
// rest goes straight to the file)
void log_crash_sync(void);
// plat_exec: this process is about to be replaced by another (the updater's restart): the lines so far into the file,
// and the standard streams this process was given back for the next one, which goes on in the same log. log_resume:
// the replacement didn't start.
void log_handover(void);
void log_resume(void);

// The logs there are, newest first (this session's first, when it writes one)
typedef struct {
    char path[1024];
    char name[96];     // "3dnewworld_2026-12-10_17-30-05.log"
    bool this_run;     // the log this session writes
    int64_t size;      // bytes
    int64_t modified;  // time(NULL) seconds: when it was last written (an earlier session's: about when it ended)
} LogFile;
int log_files(LogFile *out, int max);
// The newest log of an earlier session (the one before this one), "" if none: 1 if found
int log_previous(char *out, size_t n);

#ifdef __cplusplus
}
#endif
