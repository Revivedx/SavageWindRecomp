// Video > Automatic (benchmark): its row, and what its last run changed (runtime/ui/auto_quality_ui.mm).
#pragma once

bool auto_quality_row(void);         // on the Video page, in game: the button, then the result until it is answered;
                                     // true: a run was started, close the menu
void auto_quality_frame(void);       // once a frame with the menu's drawing: notes the settings a run starts from
const char *auto_quality_row_name(void);  // Graphics preset's text when no preset matches: "High (automatic)" or Custom
