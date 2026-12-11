// What runtime/platform/posix.c gives runtime/platform/macos.c and linux.c beyond runtime/platform.h.
#pragma once

// The session's log (runtime/log.c) in the data folder's logs/; data_dir: this OS's default data folder
// (runtime/paths.c picks the same one)
void posix_log_to_file(const char *data_dir);
