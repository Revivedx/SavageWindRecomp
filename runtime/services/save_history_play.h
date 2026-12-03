#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    HISTORY_PLAY_IDLE, HISTORY_PLAY_QUEUED, HISTORY_PLAY_LOADING,
    HISTORY_PLAY_BAD_SAVE, HISTORY_PLAY_WRONG_MODE, HISTORY_PLAY_INTERRUPTED,
} HistoryPlayStatus;

void fs_manual_history_set_retention(bool retain);
bool fs_history_play_available(void);
bool fs_history_play_ready(void);
bool fs_history_play_request(const char *id);
bool fs_history_play_native(const char *id, int source_slot, unsigned anchor_slot, bool master);
HistoryPlayStatus fs_history_play_status(void);

#ifdef __cplusplus
}
#endif
