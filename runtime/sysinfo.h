// The machine in the log, at the start: OS and its version, CPU, cores, RAM total and free; a Steam Deck or a phone
// (model, chip) says so. On Android also why the session before ended, as Android tells it (low memory, a crash, not
// responding...) - a log that just stops otherwise can't say whether the system killed the game.
#pragma once

void sysinfo_log(void);
