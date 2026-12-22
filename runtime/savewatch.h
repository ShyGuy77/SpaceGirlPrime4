// Automatic save-file snapshots, managed around each gameplay session.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
void savewatch_start(int enabled);
void savewatch_stop(void);
#ifdef __cplusplus
}
#endif
