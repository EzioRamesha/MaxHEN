#pragma once

#include <string>
#include <vector>

namespace max::daemon::folders {

struct HomeFolder {
  std::string name;
  std::vector<std::string> titles;
};

std::vector<HomeFolder> list_folders(const std::string &path = "/user/data/MaxHEN/folders.json");
bool create_folder(const std::string &name,
                   const std::vector<std::string> &titles, std::string &err_out,
                   const std::string &path = "/user/data/MaxHEN/folders.json");
bool rename_folder(const std::string &old_name, const std::string &new_name,
                   std::string &err_out,
                   const std::string &path = "/user/data/MaxHEN/folders.json");
bool delete_folder(const std::string &name, std::string &err_out,
                   const std::string &path = "/user/data/MaxHEN/folders.json");
bool set_folder_titles(const std::string &name,
                       const std::vector<std::string> &titles,
                       std::string &err_out,
                       const std::string &path = "/user/data/MaxHEN/folders.json");

} // namespace max::daemon::folders
