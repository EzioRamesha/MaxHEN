#pragma once

#include "monodef.h"

#include <string>

namespace max::shellui::music_focus {

struct NowPlayingInfo {
  std::string title;
  std::string artist;
  std::string album;
  std::string cover_path;
};

/** Read current Remote Music metadata and cover path from disk. */
NowPlayingInfo read_now_playing();

/** Attach the UI2 album-art + now-playing panel to the user_custom item. */
void attach_panel(const std::string &element_id, MonoObject *item);

/** Release pinned live UI2 handles when leaving Music Focus. */
void detach_panel();

/** Refresh track metadata and album art live on the UI thread (from background snapshot). */
void poll_live_update();

/** 60fps spectrum bars & progress bar tick (wait-free seqlock read, no-op when detached). */
void tick_spectrum_frame();

} // namespace max::shellui::music_focus
