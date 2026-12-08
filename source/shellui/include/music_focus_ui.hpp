#pragma once

#include <string>

struct _MonoObject;
using MonoObject = _MonoObject;

namespace max::shellui::music_focus {

struct NowPlayingInfo {
  std::string title;
  std::string artist;
  std::string album;
  std::string cover_path;
};

/** Read current Remote Music metadata and cover path from disk. */
NowPlayingInfo read_now_playing();

/** Attach the UI3 album-art + now-playing panel to the user_custom item. */
void attach_panel(const std::string &element_id, MonoObject *item);

} // namespace max::shellui::music_focus
