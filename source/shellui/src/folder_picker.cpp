/* Copyright (C) 2026 MaxHEN / ItsJokerZz */

#include "folders.hpp"
#include "ps5_settings_ui.hpp"

#if defined(PS5) || defined(__PROSPERO__)

#include <cJSON.hpp>

#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace max::shellui::folders {
namespace {

std::string folder_games(const std::vector<std::string> &titles) {
  constexpr size_t kShown = 4;
  std::string text =
      std::to_string(titles.size()) + (titles.size() == 1 ? " game" : " games");
  for (size_t i = 0; i < titles.size() && i < kShown; ++i)
    text += (i ? ", " : " · ") + titles[i];
  if (titles.size() > kShown)
    text += " +" + std::to_string(titles.size() - kShown);
  return text;
}

std::string lookup_title_name(const std::string &title) {
  static std::map<std::string, std::string> cache;
  auto it = cache.find(title);
  if (it != cache.end())
    return it->second;

  std::string resolved = title;
  const std::string path = "/user/appmeta/" + title + "/param.json";
  FILE *fp = std::fopen(path.c_str(), "rb");
  if (fp) {
    std::string raw;
    char buf[4096];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0 &&
           raw.size() < 262144) {
      raw.append(buf, n);
    }
    std::fclose(fp);
    if (cJSON *root = cJSON_ParseWithLength(raw.data(), raw.size())) {
      const cJSON *lp = cJSON_GetObjectItemCaseSensitive(root, "localizedParameters");
      if (cJSON_IsObject(lp)) {
        const cJSON *def_lang =
            cJSON_GetObjectItemCaseSensitive(lp, "defaultLanguage");
        const cJSON *entry =
            cJSON_IsString(def_lang) && def_lang->valuestring
                ? cJSON_GetObjectItemCaseSensitive(lp, def_lang->valuestring)
                : nullptr;
        if (!cJSON_IsObject(entry))
          entry = cJSON_GetObjectItemCaseSensitive(lp, "en-US");
        if (cJSON_IsObject(entry)) {
          const cJSON *tn = cJSON_GetObjectItemCaseSensitive(entry, "titleName");
          if (cJSON_IsString(tn) && tn->valuestring && tn->valuestring[0])
            resolved = tn->valuestring;
        }
      }
      cJSON_Delete(root);
    }
  }
  cache[title] = resolved;
  return resolved;
}

} // namespace

std::string folder_pick_xml(bool as_debug_settings) {
  ps5ui::Page page(as_debug_settings ? "id_debug_settings" : "id_folder_pick",
                   "Add to Folder");
  const std::vector<FolderSummary> folders = folder_list();

  page.button(std::string(kFolderPickPrefix) + "new", "Add to New Folder",
              std::nullopt, std::nullopt,
              "/user/data/MaxHEN/assets/icon_xml_folder.png");

  bool any = false;
  for (const FolderSummary &folder : folders)
    any = any || folder_matches_pick(folder);

  if (any)
    page.label("id_folder_existing", "Add to Existing Folder");

  for (size_t i = 0; i < folders.size(); ++i) {
    if (!folder_matches_pick(folders[i]))
      continue;
    page.link(kFolderPickPrefix + std::to_string(i), folders[i].name,
              kFolderSortFile + std::to_string(i) + ".xml",
              folder_games(folders[i].titles),
              "/user/data/MaxHEN/assets/icon_xml_folder.png");
  }

  return page.build();
}

std::string folder_sort_xml(bool as_debug_settings) {
  const FolderDraftView draft = folder_draft();
  ps5ui::Page page(as_debug_settings ? "id_debug_settings" : kFolderSortPage,
                   draft.edit ? "Edit Folder" : "Add to Existing Folder");

  if (!draft.active) {
    page.label("id_folder_draft_none",
               "Choose the game again with Add to Folder in its Options menu.");
    return page.build();
  }

  for (size_t i = 0; i < draft.titles.size(); ++i) {
    const std::string &title = draft.titles[i];
    const std::string second = title + (title == draft.added ? " · New" : "");
    page.button(kFolderSlotPrefix + std::to_string(i), lookup_title_name(title),
                second, std::nullopt,
                "/user/appmeta/" + title + "/icon0.png");
  }

  return page.build();
}

} // namespace max::shellui::folders

#endif
