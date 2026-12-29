#include "daemon_folders.hpp"

#include "http_codec.hpp"

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sys/stat.h>

namespace max::daemon::folders {
namespace {

std::mutex g_mu;

std::string trim(std::string s) {
  while (!s.empty() &&
         (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' ||
          s.front() == '\n')) {
    s.erase(s.begin());
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' ||
          s.back() == '\n')) {
    s.pop_back();
  }
  return s;
}

std::vector<HomeFolder> load_locked(const std::string &path) {
  std::vector<HomeFolder> out;
  std::ifstream ifs(path);
  if (!ifs.is_open()) return out;
  std::string text((std::istreambuf_iterator<char>(ifs)),
                   std::istreambuf_iterator<char>());

  size_t pos = text.find("\"folders\"");
  if (pos == std::string::npos) return out;
  pos = text.find('[', pos);
  if (pos == std::string::npos) return out;

  while (pos < text.size()) {
    size_t obj_start = text.find('{', pos);
    if (obj_start == std::string::npos) break;
    size_t obj_end = text.find('}', obj_start);
    if (obj_end == std::string::npos) break;
    pos = obj_end + 1;

    std::string obj = text.substr(obj_start, obj_end - obj_start + 1);
    HomeFolder f;
    if (!http::extract_json_string(obj, "name", f.name)) continue;
    f.name = trim(f.name);
    if (f.name.empty()) continue;

    size_t tpos = obj.find("\"titles\"");
    if (tpos != std::string::npos) {
      size_t arr_s = obj.find('[', tpos);
      size_t arr_e = (arr_s == std::string::npos) ? std::string::npos
                                                  : obj.find(']', arr_s);
      if (arr_s != std::string::npos && arr_e != std::string::npos) {
        size_t p = arr_s + 1;
        while (p < arr_e) {
          size_t q1 = obj.find('"', p);
          if (q1 == std::string::npos || q1 >= arr_e) break;
          size_t q2 = obj.find('"', q1 + 1);
          if (q2 == std::string::npos || q2 > arr_e) break;
          std::string tid = obj.substr(q1 + 1, q2 - q1 - 1);
          if (http::is_valid_tid(tid)) {
            f.titles.push_back(tid);
          }
          p = q2 + 1;
        }
      }
    }
    if (!f.titles.empty()) {
      out.push_back(std::move(f));
    }
  }
  return out;
}

bool save_locked(const std::string &path, const std::vector<HomeFolder> &folders,
                 std::string &err_out) {
  const size_t sl = path.rfind('/');
  if (sl != std::string::npos && sl > 0) {
    std::string dir = path.substr(0, sl);
    std::string cur;
    for (size_t i = 0; i < dir.size(); i++) {
      cur.push_back(dir[i]);
      if (dir[i] == '/' || i + 1 == dir.size()) {
        if (cur.size() > 1) ::mkdir(cur.c_str(), 0777);
      }
    }
  }

  std::string json = "{\n  \"folders\": [\n";
  for (size_t i = 0; i < folders.size(); i++) {
    if (i > 0) json += ",\n";
    json += "    {\n      \"name\": \"" + http::json_escape(folders[i].name) +
            "\",\n      \"titles\": [";
    for (size_t j = 0; j < folders[i].titles.size(); j++) {
      if (j > 0) json += ", ";
      json += "\"" + http::json_escape(folders[i].titles[j]) + "\"";
    }
    json += "]\n    }";
  }
  json += "\n  ]\n}\n";

  const std::string tmp = path + ".tmp";
  std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open() || !ofs.write(json.data(), static_cast<std::streamsize>(json.size()))) {
    err_out = "Failed writing " + tmp;
    return false;
  }
  ofs.close();
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    std::remove(tmp.c_str());
    err_out = "Failed renaming " + path;
    return false;
  }
  return true;
}

void remove_title_from_all(std::vector<HomeFolder> &folders,
                           const std::string &tid) {
  for (auto &f : folders) {
    f.titles.erase(std::remove(f.titles.begin(), f.titles.end(), tid),
                   f.titles.end());
  }
  folders.erase(std::remove_if(folders.begin(), folders.end(),
                               [](const HomeFolder &f) { return f.titles.empty(); }),
                folders.end());
}

} // namespace

std::vector<HomeFolder> list_folders(const std::string &path) {
  std::lock_guard<std::mutex> lk(g_mu);
  return load_locked(path);
}

bool create_folder(const std::string &name,
                   const std::vector<std::string> &titles, std::string &err_out,
                   const std::string &path) {
  const std::string clean = trim(name);
  if (clean.empty()) {
    err_out = "Folder name cannot be empty";
    return false;
  }
  std::vector<std::string> valid_tids;
  for (const auto &t : titles) {
    if (http::is_valid_tid(t)) valid_tids.push_back(t);
  }
  if (valid_tids.empty()) {
    err_out = "Select at least one valid Title ID (e.g. PPSA01234)";
    return false;
  }

  std::lock_guard<std::mutex> lk(g_mu);
  auto folders = load_locked(path);
  for (const auto &f : folders) {
    if (f.name == clean) {
      err_out = "Folder already exists: " + clean;
      return false;
    }
  }
  for (const auto &t : valid_tids) {
    remove_title_from_all(folders, t);
  }
  folders.push_back({clean, valid_tids});
  return save_locked(path, folders, err_out);
}

bool rename_folder(const std::string &old_name, const std::string &new_name,
                   std::string &err_out, const std::string &path) {
  const std::string old_c = trim(old_name);
  const std::string new_c = trim(new_name);
  if (old_c.empty() || new_c.empty()) {
    err_out = "Folder name cannot be empty";
    return false;
  }

  std::lock_guard<std::mutex> lk(g_mu);
  auto folders = load_locked(path);
  int idx = -1;
  for (size_t i = 0; i < folders.size(); i++) {
    if (folders[i].name == new_c && folders[i].name != old_c) {
      err_out = "A folder named '" + new_c + "' already exists";
      return false;
    }
    if (folders[i].name == old_c) {
      idx = static_cast<int>(i);
    }
  }
  if (idx < 0) {
    err_out = "Folder not found: " + old_c;
    return false;
  }
  folders[static_cast<size_t>(idx)].name = new_c;
  return save_locked(path, folders, err_out);
}

bool delete_folder(const std::string &name, std::string &err_out,
                   const std::string &path) {
  const std::string clean = trim(name);
  std::lock_guard<std::mutex> lk(g_mu);
  auto folders = load_locked(path);
  const size_t before = folders.size();
  folders.erase(std::remove_if(folders.begin(), folders.end(),
                               [&](const HomeFolder &f) { return f.name == clean; }),
                folders.end());
  if (folders.size() == before) {
    err_out = "Folder not found: " + clean;
    return false;
  }
  return save_locked(path, folders, err_out);
}

bool set_folder_titles(const std::string &name,
                       const std::vector<std::string> &titles,
                       std::string &err_out, const std::string &path) {
  const std::string clean = trim(name);
  std::vector<std::string> valid_tids;
  for (const auto &t : titles) {
    if (http::is_valid_tid(t)) valid_tids.push_back(t);
  }
  if (valid_tids.empty()) {
    return delete_folder(clean, err_out, path);
  }

  std::lock_guard<std::mutex> lk(g_mu);
  auto folders = load_locked(path);
  for (const auto &t : valid_tids) {
    for (auto &f : folders) {
      if (f.name != clean) {
        f.titles.erase(std::remove(f.titles.begin(), f.titles.end(), t),
                       f.titles.end());
      }
    }
  }
  bool updated = false;
  for (auto &f : folders) {
    if (f.name == clean) {
      f.titles = valid_tids;
      updated = true;
      break;
    }
  }
  folders.erase(std::remove_if(folders.begin(), folders.end(),
                               [](const HomeFolder &f) { return f.titles.empty(); }),
                folders.end());
  if (!updated) {
    folders.push_back({clean, valid_tids});
  }
  return save_locked(path, folders, err_out);
}

} // namespace max::daemon::folders
