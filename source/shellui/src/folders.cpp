/* Copyright (C) 2026 MaxHEN / ItsJokerZz */

#include "folders.hpp"
#include "external_symbols.hpp"
#include "hooked_funcs.hpp"
#include "shellui_runtime.hpp"
#include "shellui_state.hpp"

#include <cJSON.hpp>
#include <max/log.h>
#include <max/proc_query.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <map>
#include <mutex>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <vector>

#if defined(PS5) || defined(__PROSPERO__)

int ItemzLaunchByUri(const char *uri);
void shellui_request_home_reload();

namespace max::shellui::folders {
namespace {

constexpr char kFoldersFile[] = "/user/data/MaxHEN/folders.json";
constexpr char kUriPrefix[] = "MaxHEN?Folder";
constexpr size_t kMaxFolders = 16;
constexpr size_t kMaxTitles = 64;
constexpr size_t kMaxNameBytes = 32;
constexpr auto kOptionsWindow = std::chrono::seconds(3);
constexpr auto kMenuBuildWindow = std::chrono::seconds(1);
constexpr auto kRenameWindow = std::chrono::seconds(300);
constexpr auto kSyncWindow = std::chrono::seconds(5);
constexpr auto kPickWindow = std::chrono::minutes(5);
constexpr int kPageCloseFrames = 30;
constexpr int kNewFolderKeyboardFrames = 45;
constexpr int kKeyboardSettleFrames = 90;
constexpr int kKeyboardWaitFrames = 300;
constexpr int kImeEventsPerFrame = 32;
constexpr int kKeyboardRetries = 2;
constexpr auto kKeyboardTakenWindow = std::chrono::seconds(5);
constexpr int kImeDialogWindow = 2;
constexpr uint32_t kImeCenter = 1;
constexpr uint32_t kImePressClose = 2, kImePressEnter = 3,
                   kImeConfirmPreedit = 5, kImeInsertText = 6,
                   kImeBackspace = 9, kImeDeleteAllBeforeCaret = 10,
                   kImeDeleteAll = 11, kImeAbort = 23, kImeUpdateText = 38,
                   kImeTerminate = 43;
constexpr char kImeNamespace[] = "Sce.PlayStation.Core.Ime";
constexpr char kHomeUri[] = "pshomeui:navigateToHome";

using Folder = FolderSummary;

struct ImePosition {
  float x, y;
  uint32_t horizontal, vertical;
};

struct MonoRoot {
  uint32_t handle = 0;
  MonoObject *obj = nullptr;
  explicit MonoRoot(MonoObject *o) : obj(o) {
    if (obj && mono_gchandle_new)
      handle = mono_gchandle_new(obj, 0);
  }
  ~MonoRoot() {
    if (handle && mono_gchandle_free)
      mono_gchandle_free(handle);
  }
  MonoObject *get() const { return obj; }
};

MonoObject *handle_target(uint32_t handle) {
  return (handle && mono_gchandle_get_target)
             ? mono_gchandle_get_target(handle)
             : nullptr;
}

void release_handle(uint32_t *handle) {
  if (handle && *handle) {
    if (mono_gchandle_free)
      mono_gchandle_free(*handle);
    *handle = 0;
  }
}

std::mutex folders_lock;
std::mutex spaces_lock;
std::map<std::string, char> title_spaces;
std::string options_title;
std::chrono::steady_clock::time_point options_time;
std::string active_menu_title;
std::chrono::steady_clock::time_point menu_until;
int rename_index = -1;
std::chrono::steady_clock::time_point rename_time;
std::string pick_title;
std::chrono::steady_clock::time_point pick_time;
bool go_home = false;
bool leave_folder = false;
int close_pages = 0;
int close_wait = 0;
FolderDraftView draft;
unsigned folders_version = 1;
bool sync_pending = false;
std::map<unsigned, std::string> running_sync_state;
std::chrono::steady_clock::time_point sync_deadline;
bool keyboard_request = false;
uint32_t keyboard_client = 0;
uint32_t keyboard_queue = 0;
int keyboard_delay = 0;
int keyboard_waited = 0;
int keyboard_settle = 0;
int keyboard_retries = 0;
std::chrono::steady_clock::time_point keyboard_opened;
std::string keyboard_text;
std::string keyboard_title = "Rename Folder";
bool keyboard_search = false;
std::mutex search_lock;
std::string search_initial;
std::string search_result;
int search_state = -1;

std::string read_text_file(const char *path) {
  if (!path)
    return {};
  FILE *fp = std::fopen(path, "rb");
  if (!fp)
    return {};
  std::string out;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof(buf), fp)) > 0 && out.size() < 1048576)
    out.append(buf, n);
  std::fclose(fp);
  return out;
}

bool valid_title(const std::string &id) {
  if (id.size() != 9 || id == "NPXS40071" || id == "NPXS40139")
    return false;
  for (char c : id)
    if (!std::isalnum(static_cast<unsigned char>(c)))
      return false;
  return true;
}

std::string describe_folders(const std::vector<Folder> &folders) {
  std::string text = std::to_string(folders.size()) + " folder(s)";
  for (const Folder &folder : folders)
    text +=
        " " + folder.name + "[" + std::to_string(folder.titles.size()) + "]";
  return text;
}

std::vector<Folder> load_folders() {
  std::vector<Folder> folders;
  const std::string text = read_text_file(kFoldersFile);
  if (text.empty())
    return folders;

  cJSON *root = cJSON_ParseWithLength(text.data(), text.size());
  const cJSON *arr =
      root ? cJSON_GetObjectItemCaseSensitive(root, "folders") : nullptr;
  if (!cJSON_IsArray(arr)) {
    if (root)
      cJSON_Delete(root);
    return folders;
  }

  cJSON *entry = nullptr;
  cJSON_ArrayForEach(entry, arr) {
    if (!cJSON_IsObject(entry) || folders.size() >= kMaxFolders)
      continue;
    Folder folder;
    const cJSON *name = cJSON_GetObjectItemCaseSensitive(entry, "name");
    if (cJSON_IsString(name) && name->valuestring)
      folder.name = name->valuestring;
    const cJSON *titles = cJSON_GetObjectItemCaseSensitive(entry, "titles");
    if (cJSON_IsArray(titles)) {
      cJSON *t = nullptr;
      cJSON_ArrayForEach(t, titles) {
        if (cJSON_IsString(t) && t->valuestring &&
            folder.titles.size() < kMaxTitles && valid_title(t->valuestring)) {
          folder.titles.emplace_back(t->valuestring);
        }
      }
    }
    if (!folder.name.empty() && !folder.titles.empty())
      folders.push_back(std::move(folder));
  }

  cJSON_Delete(root);
  return folders;
}

std::string folders_json_array_str(const std::vector<Folder> &folders,
                                   bool icons) {
  cJSON *list = cJSON_CreateArray();
  std::vector<std::string> kept;
  for (const Folder &folder : folders) {
    const std::string icon = icons ? folder_icon(folder.titles) : "";
    if (!icon.empty())
      kept.push_back(icon);
    cJSON *obj = cJSON_CreateObject();
    cJSON_AddStringToObject(obj, "name", folder.name.c_str());
    cJSON *tarr = cJSON_CreateArray();
    for (const std::string &t : folder.titles)
      cJSON_AddItemToArray(tarr, cJSON_CreateString(t.c_str()));
    cJSON_AddItemToObject(obj, "titles", tarr);
    cJSON_AddStringToObject(obj, "icon", icon.c_str());
    cJSON_AddItemToArray(list, obj);
  }
  if (icons)
    folder_icons_prune(kept);

  char *printed = cJSON_PrintUnformatted(list);
  std::string out = printed ? printed : "[]";
  cJSON_free(printed);
  cJSON_Delete(list);
  return out;
}

bool save_folders(const std::vector<Folder> &folders) {
  cJSON *root = cJSON_CreateObject();
  cJSON *arr = cJSON_Parse(folders_json_array_str(folders, false).c_str());
  cJSON_AddItemToObject(root, "folders", arr ? arr : cJSON_CreateArray());
  char *printed = cJSON_Print(root);
  std::string text = printed ? std::string(printed) + "\n" : "{}\n";
  cJSON_free(printed);
  cJSON_Delete(root);

  (void)::mkdir("/user/data/MaxHEN", 0777);
  const std::string temp = std::string(kFoldersFile) + ".tmp";
  FILE *file = std::fopen(temp.c_str(), "wb");
  if (!file)
    return false;
  bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size();
  written = (std::fclose(file) == 0) && written;
  if (!written || std::rename(temp.c_str(), kFoldersFile) != 0) {
    (void)std::remove(temp.c_str());
    return false;
  }
  LOG_INFO("[Folders] Saved %s", describe_folders(folders).c_str());
  return true;
}

int folder_of(const std::vector<Folder> &folders, const std::string &title) {
  for (size_t i = 0; i < folders.size(); ++i)
    for (const std::string &member : folders[i].titles)
      if (member == title)
        return static_cast<int>(i);
  return -1;
}

void remove_title(std::vector<Folder> &folders, const std::string &title) {
  for (Folder &folder : folders)
    std::erase(folder.titles, title);
  std::erase_if(folders,
                [](const Folder &folder) { return folder.titles.empty(); });
}

std::string next_name(const std::vector<Folder> &folders) {
  for (int n = 1;; ++n) {
    const std::string name = "Folder " + std::to_string(n);
    bool used = false;
    for (const Folder &folder : folders)
      used = used || folder.name == name;
    if (!used)
      return name;
  }
}

void folders_changed() {
  ++folders_version;
  if (!home_folders_active()) {
    shellui_request_home_reload();
    return;
  }
  sync_pending = true;
  sync_deadline = std::chrono::steady_clock::now() + kSyncWindow;
}

std::string query_value(const std::string &uri, const std::string &key) {
  for (size_t at = uri.find(key + "="); at != std::string::npos;
       at = uri.find(key + "=", at + 1)) {
    if (at && uri[at - 1] != '&' && uri[at - 1] != '?')
      continue;
    const size_t start = at + key.size() + 1;
    const size_t end = uri.find('&', start);
    return end == std::string::npos ? uri.substr(start)
                                    : uri.substr(start, end - start);
  }
  return {};
}

std::vector<std::string> folder_names() {
  std::lock_guard<std::mutex> guard(folders_lock);
  std::vector<std::string> names;
  for (const Folder &folder : load_folders())
    names.push_back(folder.name);
  return names;
}

std::string clean_folder_name(const std::string &text) {
  std::string name;
  for (unsigned char c : text) {
    if (c == '\r' || c == '\n' || c == '\t')
      name += ' ';
    else if (c >= 0x20 && c != 0x7f)
      name += static_cast<char>(c);
    if (name.size() >= kMaxNameBytes)
      break;
  }
  const size_t first = name.find_first_not_of(' ');
  if (first == std::string::npos)
    return {};
  const size_t last = name.find_last_not_of(' ');
  return name.substr(first, last - first + 1);
}

int folder_rename_index() {
  std::lock_guard<std::mutex> guard(folders_lock);
  if (rename_index < 0)
    return -1;
  if (std::chrono::steady_clock::now() - rename_time > kRenameWindow) {
    rename_index = -1;
    return -1;
  }
  return rename_index;
}

void rename_folder(int index, const std::string &raw) {
  const std::string name = clean_folder_name(raw);
  if (name.empty())
    return;

  std::lock_guard<std::mutex> guard(folders_lock);
  std::vector<Folder> folders = load_folders();
  if (index < 0 || static_cast<size_t>(index) >= folders.size())
    return;
  if (folders[index].name == name)
    return;
  folders[index].name = name;
  if (save_folders(folders))
    folders_changed();
}

MonoClass *ime_class(const char *name) {
  static MonoImage *image = nullptr;
  if (!image && Root_Domain && mono_domain_assembly_open &&
      mono_assembly_get_image) {
    MonoAssembly *a = mono_domain_assembly_open(Root_Domain, "Sce.PlayStation.Ime.dll");
    if (a)
      image = mono_assembly_get_image(a);
  }
  return (image && mono_class_from_name)
             ? mono_class_from_name(image, kImeNamespace, name)
             : nullptr;
}

MonoMethod *find_method(MonoClass *klass, const char *name, int params) {
  return (klass && mono_class_get_method_from_name)
             ? mono_class_get_method_from_name(klass, name, params)
             : nullptr;
}

MonoObject *invoke_managed(MonoMethod *method, MonoObject *obj, void **args,
                           int *ok) {
  if (ok)
    *ok = 0;
  if (!method || !mono_runtime_invoke)
    return nullptr;
  MonoObject *exc = nullptr;
  MonoObject *res = mono_runtime_invoke(method, obj, args, &exc);
  if (ok)
    *ok = (exc == nullptr) ? 1 : 0;
  return res;
}

MonoObject *new_instance(MonoClass *klass) {
  if (!klass || !Root_Domain || !mono_object_new)
    return nullptr;
  MonoObject *obj = mono_object_new(Root_Domain, klass);
  if (obj && mono_runtime_object_init)
    mono_runtime_object_init(obj);
  return obj;
}

void set_field(MonoObject *object, const char *name, void *value) {
  if (!object || !mono_object_get_class || !mono_class_get_field_from_name ||
      !mono_field_set_value)
    return;
  MonoClassField *field =
      mono_class_get_field_from_name(mono_object_get_class(object), name);
  if (field)
    mono_field_set_value(object, field, value);
}

uint32_t read_uint(MonoObject *object, const char *name) {
  uint32_t value = 0;
  if (!object || !mono_object_get_class || !mono_class_get_field_from_name ||
      !mono_field_get_value)
    return value;
  MonoClassField *field =
      mono_class_get_field_from_name(mono_object_get_class(object), name);
  if (field)
    mono_field_get_value(object, field, &value);
  return value;
}

MonoObject *get_field_obj(MonoObject *object, const char *name) {
  MonoObject *value = nullptr;
  if (!object || !mono_object_get_class || !mono_class_get_field_from_name ||
      !mono_field_get_value)
    return nullptr;
  MonoClassField *field =
      mono_class_get_field_from_name(mono_object_get_class(object), name);
  if (field)
    mono_field_get_value(object, field, &value);
  return value;
}

template <typename T> T unbox_val(MonoObject *obj) {
  if (!obj || !mono_object_unbox)
    return T{};
  return *reinterpret_cast<T *>(mono_object_unbox(obj));
}

MonoObject *new_event_queue() {
  MonoImage *ui3 = nullptr;
  if (Root_Domain && mono_domain_assembly_open && mono_assembly_get_image) {
    MonoAssembly *a =
        mono_domain_assembly_open(Root_Domain, "Sce.PlayStation.PUI.UI3.dll");
    if (a)
      ui3 = mono_assembly_get_image(a);
  }
  MonoClass *edit =
      (ui3 && mono_class_from_name)
          ? mono_class_from_name(ui3, "Sce.PlayStation.PUI.UI3",
                                 "TextFieldEditIme")
          : nullptr;
  MonoClassField *history =
      (edit && mono_class_get_field_from_name)
          ? mono_class_get_field_from_name(edit, "imeEventHistory")
          : nullptr;
  MonoClass *klass =
      (history && mono_field_get_type && mono_class_from_mono_type)
          ? mono_class_from_mono_type(mono_field_get_type(history))
          : nullptr;
  if (!klass || !Root_Domain || !mono_object_new)
    return nullptr;
  MonoRoot queue(mono_object_new(Root_Domain, klass));
  if (!queue.get())
    return nullptr;
  int ok = 0;
  invoke_managed(find_method(klass, ".ctor", 0), queue.get(), nullptr, &ok);
  if (!ok) {
    int cap = kImeEventsPerFrame;
    void *args[] = {&cap};
    InvokeByDesc(klass, ":.ctor(int)", queue.get(), args);
    ok = 1;
  }
  return ok ? queue.get() : nullptr;
}

void close_keyboard() {
  if (MonoObject *client = handle_target(keyboard_client)) {
    int ok = 0;
    invoke_managed(find_method(mono_object_get_class(client), "Close", 0),
                   client, nullptr, &ok);
  }
  release_handle(&keyboard_client);
  release_handle(&keyboard_queue);
  keyboard_text.clear();
}

bool open_keyboard(const std::string &name) {
  LOG_INFO("[Folders] open_keyboard('%s')", name.c_str());
  MonoDomain *dom = (mono_domain_get && mono_domain_get()) ? mono_domain_get() : Root_Domain;
  if (!dom)
    return false;
  MonoClass *client_class = ime_class("ImeClient");
  MonoClass *param_class = ime_class("ImeParam");
  MonoClass *handler_class = ime_class("ImeEventHandler");
  MonoImage *corlib = mono_get_corlib ? mono_get_corlib() : nullptr;
  MonoClass *delegate_class =
      (corlib && mono_class_from_name)
          ? mono_class_from_name(corlib, "System", "Delegate")
          : nullptr;
  if (!client_class || !param_class || !handler_class || !delegate_class ||
      !mono_class_get_type || !mono_type_get_object) {
    LOG_WARN("[Folders] IME classes/symbols missing (%p %p %p %p)",
             (void *)client_class, (void *)param_class,
             (void *)handler_class, (void *)delegate_class);
    return false;
  }

  MonoRoot client(new_instance(client_class));
  MonoRoot queue(new_event_queue());
  MonoRoot blank(new_instance(param_class));
  if (!client.get() || !queue.get() || !blank.get())
    return false;

  MonoObject *initial = blank.get();
  void *init_args[] = {&initial};
  int ok = 0;
  invoke_managed(find_method(client_class, "InitImeParam", 1), client.get(),
                 init_args, &ok);

  MonoRoot param(ok && initial ? initial : blank.get());
  MonoString *method = mono_string_new(dom, "Enqueue");
  void *bind_args[] = {
      mono_type_get_object(dom, mono_class_get_type(handler_class)),
      queue.get(), method};
  MonoRoot handler(InvokeByDesc(delegate_class,
                                ":CreateDelegate(System.Type,object,string)",
                                nullptr, bind_args));
  if (!handler.get()) {
    LOG_WARN("[Folders] CreateDelegate for ImeEventHandler failed");
    return false;
  }

  MonoObject *settings = param.get();
  int user = -1;
  int window = kImeDialogWindow;
  uint16_t length = kMaxNameBytes;
  ImePosition position = {960.0f, 540.0f, kImeCenter, kImeCenter};
  if (sceUserServiceGetForegroundUser(&user) == 0)
    set_field(settings, "UserId", &user);
  set_field(settings, "ImeType", &window);
  set_field(settings, "MaxStringLength", &length);
  set_field(settings, "DialogPositionInfo", &position);
  set_field(settings, "Title",
            mono_string_new(dom, keyboard_title.c_str()));
  set_field(settings, "InitString", mono_string_new(dom, name.c_str()));
  set_field(settings, "Handler", handler.get());

  void *open_args[] = {settings};
  MonoObject *result = invoke_managed(find_method(client_class, "Open", 1),
                                      client.get(), open_args, &ok);
  const int code = ok ? unbox_val<int>(result) : -1;
  if (!ok || code < 0) {
    int dummy = 0;
    invoke_managed(find_method(client_class, "Close", 0), client.get(), nullptr,
                   &dummy);
    return false;
  }

  keyboard_client = mono_gchandle_new(client.get(), 0);
  keyboard_queue = mono_gchandle_new(queue.get(), 0);
  keyboard_text = name;
  keyboard_opened = std::chrono::steady_clock::now();
  return true;
}

bool next_keyboard_event(MonoObject *queue, uint32_t &id, std::string &text,
                         bool &has_text) {
  MonoClass *klass = mono_object_get_class(queue);
  MonoProperty *count_prop =
      mono_class_get_property_from_name(klass, "Count");
  MonoMethod *count_get =
      count_prop ? mono_property_get_get_method(count_prop) : nullptr;
  int ok = 0;
  const int count = unbox_val<int>(invoke_managed(count_get, queue, nullptr, &ok));
  if (!ok || count <= 0)
    return false;

  MonoRoot event(
      invoke_managed(find_method(klass, "Dequeue", 0), queue, nullptr, &ok));
  if (!ok || !event.get())
    return false;

  id = read_uint(event.get(), "Id");
  MonoRoot param(get_field_obj(event.get(), "Param"));
  MonoString *confirmed =
      param.get() ? reinterpret_cast<MonoString *>(
                        get_field_obj(param.get(), "ConfirmedString"))
                  : nullptr;
  has_text = confirmed != nullptr;
  text = Mono_to_String(confirmed);
  return true;
}

void pop_character(std::string &text) {
  while (!text.empty()) {
    const unsigned char last = static_cast<unsigned char>(text.back());
    text.pop_back();
    if ((last & 0xC0) != 0x80)
      break;
  }
}

void run_folder_sync_fallback() {
  bool reload = false;
  {
    std::lock_guard<std::mutex> guard(folders_lock);
    if (sync_pending && std::chrono::steady_clock::now() > sync_deadline) {
      sync_pending = false;
      reload = true;
    }
  }
  if (reload)
    shellui_request_home_reload();
}

void run_page_closing() {
  if (close_pages <= 0)
    return;
  if (close_wait > 0) {
    --close_wait;
    return;
  }
  --close_pages;
  close_wait = kPageCloseFrames;
  if (!close_settings_page()) {
    close_pages = 0;
    go_home = true;
  }
}

void finish_search(const std::string &text, bool accepted) {
  std::lock_guard<std::mutex> guard(search_lock);
  search_result = text;
  search_state = accepted ? 1 : 0;
}

void run_keyboard_request() {
  if (!keyboard_request)
    return;
  if (keyboard_search) {
    std::string initial;
    {
      std::lock_guard<std::mutex> guard(search_lock);
      initial = search_initial;
    }
    keyboard_request = false;
    close_keyboard();
    if (!open_keyboard(initial)) {
      close_keyboard();
      keyboard_search = false;
      finish_search(initial, false);
    }
    return;
  }
  if (keyboard_delay > 0) {
    --keyboard_delay;
    return;
  }
  if (settings_page_open() && keyboard_waited < kKeyboardWaitFrames) {
    ++keyboard_waited;
    keyboard_settle = 0;
    return;
  }
  if (keyboard_settle < kKeyboardSettleFrames) {
    ++keyboard_settle;
    return;
  }
  keyboard_waited = 0;
  keyboard_settle = 0;
  keyboard_request = false;
  close_keyboard();

  const int index = folder_rename_index();
  const std::vector<std::string> names = folder_names();
  if (index >= 0 && static_cast<size_t>(index) < names.size() &&
      !open_keyboard(names[index])) {
    close_keyboard();
  }
}

void run_keyboard_events() {
  if (!keyboard_client)
    return;
  MonoObject *client = handle_target(keyboard_client);
  MonoObject *queue = handle_target(keyboard_queue);
  bool done = false, accepted = false;
  uint32_t closed_by = 0;
  std::string result;

  if (client) {
    int ok = 0;
    invoke_managed(find_method(mono_object_get_class(client), "Update", 0),
                   client, nullptr, &ok);
  }

  for (int i = 0; queue && !done && i < kImeEventsPerFrame; ++i) {
    uint32_t id = 0;
    std::string text;
    bool has_text = false;
    if (!next_keyboard_event(queue, id, text, has_text))
      break;
    switch (id) {
    case kImeConfirmPreedit:
    case kImeInsertText:
      keyboard_text += text;
      break;
    case kImeUpdateText:
      if (has_text)
        keyboard_text = text;
      break;
    case kImeBackspace:
      pop_character(keyboard_text);
      break;
    case kImeDeleteAllBeforeCaret:
    case kImeDeleteAll:
      keyboard_text.clear();
      break;
    case kImePressEnter:
      result = text.empty() ? keyboard_text : text;
      accepted = done = true;
      break;
    case kImePressClose:
    case kImeAbort:
    case kImeTerminate:
      closed_by = id;
      done = true;
      break;
    }
  }

  if (!done)
    return;

  if (keyboard_search) {
    close_keyboard();
    keyboard_search = false;
    finish_search(result, accepted);
    return;
  }

  const int index = folder_rename_index();
  close_keyboard();
  if (!accepted) {
    const bool taken =
        closed_by != kImePressClose && index >= 0 &&
        keyboard_retries < kKeyboardRetries &&
        std::chrono::steady_clock::now() - keyboard_opened <=
            kKeyboardTakenWindow;
    if (taken) {
      ++keyboard_retries;
      keyboard_request = true;
      keyboard_delay = kNewFolderKeyboardFrames;
      std::lock_guard<std::mutex> guard(folders_lock);
      rename_time = std::chrono::steady_clock::now();
    }
    return;
  }
  if (index >= 0)
    rename_folder(index, result);
}

void *leave_folder_thread(void *) {
  (void)ItemzLaunchByUri("pshomeui:navigateToHome?bootCondition=psButton");
  return nullptr;
}

void run_go_home() {
  if (leave_folder) {
    leave_folder = false;
    pthread_t thread{};
    if (pthread_create(&thread, nullptr, leave_folder_thread, nullptr) == 0)
      pthread_detach(thread);
  }
  const auto boot3 = max::shellui::runtime().hooks.boot_3;
  MonoDomain *dom = (mono_domain_get && mono_domain_get()) ? mono_domain_get() : Root_Domain;
  if (!go_home || !boot3 || !dom)
    return;
  go_home = false;
  LOG_INFO("[Folders] Navigating home via BootHelper");
  MonoRoot home(reinterpret_cast<MonoObject *>(mono_string_new(dom, kHomeUri)));
  if (home.get())
    boot3(reinterpret_cast<MonoString *>(home.get()), 0, nullptr);
}

std::string running_title_id(bool *is_media) {
  if (is_media)
    *is_media = false;
  max_bigapp_process_t proc{};
  if (max_resolve_running_bigapp(&proc) != 0 || proc.pid <= 1 ||
      !sceKernelGetAppInfo) {
    return {};
  }
  app_info_t info{};
  if (sceKernelGetAppInfo(proc.pid, &info) != 0)
    return {};
  info.title_id[9] = '\0';
  if (!valid_title(info.title_id))
    return {};
  if (is_media) {
    for (const char *base :
         {"/system_data/priv/appmeta/", "/user/appmeta/",
          "/system_data/priv/appmeta/external/", "/user/appmeta/external/"}) {
      const std::string p = std::string(base) + info.title_id + "/param.json";
      const std::string meta = read_text_file(p.c_str());
      if (meta.empty())
        continue;
      if (cJSON *app = cJSON_ParseWithLength(meta.data(), meta.size())) {
        const cJSON *cat =
            cJSON_GetObjectItemCaseSensitive(app, "applicationCategoryType");
        if (cJSON_IsNumber(cat))
          *is_media = cat->valuedouble > 0;
        cJSON_Delete(app);
      }
      break;
    }
  }
  return info.title_id;
}

std::string home_running_data(std::string *title_out = nullptr,
                              bool *media_out = nullptr) {
  bool media = false;
  const std::string running = running_title_id(&media);
  if (title_out)
    *title_out = running;
  if (media_out)
    *media_out = media;
  const bool show_ids = shellui_settings().display_tids;
  return std::string(kScriptGlobal) + ".__maxhenRunningTitle = \"" + running +
         "\";\n" + kScriptGlobal +
         ".__maxhenRunningMedia = " + (media ? "true" : "false") + ";\n" +
         kScriptGlobal +
         ".__maxhenTitleIds = " + (show_ids ? "true" : "false") + ";\n";
}

std::mutex versions_lock;
std::string versions_text = "{}";
std::atomic<unsigned> versions_generation{0};
std::atomic<bool> versions_busy{false};

void *title_versions_thread(void *) {
  cJSON *obj = cJSON_CreateObject();
  if (DIR *d = opendir("/user/appmeta")) {
    while (dirent *ent = readdir(d)) {
      if (!valid_title(ent->d_name))
        continue;
      const std::string p =
          std::string("/user/appmeta/") + ent->d_name + "/param.json";
      const std::string meta = read_text_file(p.c_str());
      if (meta.empty())
        continue;
      if (cJSON *app = cJSON_ParseWithLength(meta.data(), meta.size())) {
        const cJSON *ver =
            cJSON_GetObjectItemCaseSensitive(app, "contentVersion");
        if (!cJSON_IsString(ver) || !ver->valuestring || !ver->valuestring[0])
          ver = cJSON_GetObjectItemCaseSensitive(app, "version");
        if (cJSON_IsString(ver) && ver->valuestring && ver->valuestring[0])
          cJSON_AddStringToObject(obj, ent->d_name, ver->valuestring);
        cJSON_Delete(app);
      }
    }
    closedir(d);
  }
  char *printed = cJSON_PrintUnformatted(obj);
  const std::string next = printed ? printed : "{}";
  cJSON_free(printed);
  cJSON_Delete(obj);
  {
    std::lock_guard<std::mutex> guard(versions_lock);
    if (next != versions_text) {
      versions_text = next;
      versions_generation.fetch_add(1, std::memory_order_acq_rel);
    }
  }
  versions_busy.store(false, std::memory_order_release);
  return nullptr;
}

void refresh_title_versions() {
  if (!shellui_settings().display_tids ||
      versions_busy.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  pthread_t thread{};
  if (pthread_create(&thread, nullptr, title_versions_thread, nullptr) == 0)
    pthread_detach(thread);
  else
    versions_busy.store(false, std::memory_order_release);
}

std::string title_versions_data() {
  std::lock_guard<std::mutex> guard(versions_lock);
  return std::string(kScriptGlobal) + ".__maxhenVersions = " + versions_text +
         ";\n";
}

} // namespace

std::vector<FolderOption> folder_options(const std::string &title) {
  std::vector<FolderOption> options;
  if (!valid_title(title))
    return options;

  std::lock_guard<std::mutex> guard(folders_lock);
  const std::vector<Folder> folders = load_folders();
  const int current = folder_of(folders, title);
  const std::string prefix = kUriPrefix;
  const std::string suffix = "&titleid=" + title;

  if (current >= 0) {
    options.push_back({"MENU_ID_FOLDER_REMOVE",
                       "★ Remove from " + folders[current].name,
                       prefix + "Remove" + suffix});
    return options;
  }
  options.push_back(
      {"MENU_ID_FOLDER_PICK", "★ Add to Folder", prefix + "Pick" + suffix});
  return options;
}

FolderUri handle_folder_uri(const std::string &uri) {
  const size_t at = uri.find(kUriPrefix);
  if (at == std::string::npos)
    return FolderUri::NotOurs;

  const std::string action = uri.substr(at + sizeof(kUriPrefix) - 1);
  const std::string title = query_value(uri, "titleid");
  if (!valid_title(title))
    return FolderUri::Done;

  std::lock_guard<std::mutex> guard(folders_lock);
  std::vector<Folder> folders = load_folders();
  std::string result;
  bool emptied = false;

  if (action.starts_with("Pick")) {
    pick_title = title;
    pick_time = std::chrono::steady_clock::now();
    return FolderUri::OpenPick;
  }
  if (action.starts_with("Edit")) {
    const int index = folder_of(folders, title);
    if (index < 0)
      return FolderUri::Done;
    draft = FolderDraftView{};
    draft.active = true;
    draft.edit = true;
    draft.slot = index;
    draft.folder = folders[index].name;
    draft.titles = folders[index].titles;
    return FolderUri::OpenEdit;
  }
  if (action.starts_with("Rename")) {
    const int index = folder_of(folders, title);
    if (index < 0)
      return FolderUri::Done;
    rename_index = index;
    rename_time = std::chrono::steady_clock::now();
    keyboard_request = true;
    keyboard_retries = 0;
    keyboard_delay = 0;
    keyboard_title = "Rename Folder";
    keyboard_search = false;
    return FolderUri::OpenRename;
  }
  if (action.starts_with("Delete")) {
    const int index = folder_of(folders, title);
    if (index >= 0) {
      result = "deleted";
      folders.erase(folders.begin() + index);
    }
  } else if (action.starts_with("New")) {
    remove_title(folders, title);
    if (folders.size() < kMaxFolders) {
      folders.push_back({next_name(folders), {title}});
      result = "added";
    }
  } else if (action.starts_with("Remove")) {
    const int index = folder_of(folders, title);
    emptied = index >= 0 && folders[index].titles.size() <= 1;
    remove_title(folders, title);
    result = "removed";
  }

  if (result.empty())
    return FolderUri::Done;
  if (!save_folders(folders))
    return FolderUri::Done;
  folders_changed();
  if (emptied)
    leave_folder = true;
  return FolderUri::Done;
}

std::string home_folders_data(unsigned *version) {
  std::lock_guard<std::mutex> guard(folders_lock);
  const std::vector<Folder> folders = load_folders();
  if (version)
    *version = folders_version;
  refresh_title_versions();
  return std::string(kScriptGlobal) +
         ".__maxhenFolders = " + folders_json_array_str(folders, true) +
         ";\n" + kScriptGlobal +
         ".__maxhenFoldersVersion = " + std::to_string(folders_version) +
         ";\n" + home_running_data() + title_versions_data();
}

std::string home_folders_update(unsigned instance, unsigned seen,
                                unsigned *version) {
  std::lock_guard<std::mutex> guard(folders_lock);
  static time_t last_file_mtime = 0;
  static off_t last_file_size = -1;
  struct stat fst {};
  if (::stat(kFoldersFile, &fst) == 0) {
    if (last_file_size >= 0 &&
        (fst.st_mtime != last_file_mtime || fst.st_size != last_file_size)) {
      ++folders_version;
    }
    last_file_mtime = fst.st_mtime;
    last_file_size = fst.st_size;
  }
  *version = folders_version;
  std::string running;
  bool media = false;
  const std::string running_script = home_running_data(&running, &media);
  const std::string state =
      running + (media ? "|media" : "|game") +
      (shellui_settings().display_tids ? "|ids" : "") + "|" +
      std::to_string(versions_generation.load(std::memory_order_acquire));
  const auto previous = running_sync_state.find(instance);
  const bool running_changed =
      previous == running_sync_state.end() || previous->second != state;
  if (!running_changed && seen == folders_version)
    return {};
  if (running_changed) {
    running_sync_state[instance] = state;
    refresh_title_versions();
  }
  std::string script =
      running_changed ? running_script + title_versions_data() : std::string();
  if (seen != folders_version) {
    script += std::string(kScriptGlobal) + ".__maxhenFoldersSync(" +
              folders_json_array_str(load_folders(), true) + ", " +
              std::to_string(folders_version) + ");\n";
  }
  return script;
}

void home_folders_synced(unsigned version) {
  std::lock_guard<std::mutex> guard(folders_lock);
  if (version == folders_version)
    sync_pending = false;
}

void remember_folder_options(const std::string &title) {
  if (!valid_title(title))
    return;
  std::lock_guard<std::mutex> guard(folders_lock);
  active_menu_title.clear();
  options_title = title;
  options_time = std::chrono::steady_clock::now();
}

FolderMenuStep folder_menu_step(const std::string &title,
                                std::string *folder_title) {
  std::lock_guard<std::mutex> guard(folders_lock);
  const auto now = std::chrono::steady_clock::now();
  if (!active_menu_title.empty() && now < menu_until &&
      (title.empty() || title == active_menu_title))
    return FolderMenuStep::Drop;
  active_menu_title.clear();
  if (options_title.empty())
    return FolderMenuStep::None;
  if (now - options_time > kOptionsWindow) {
    options_title.clear();
    return FolderMenuStep::None;
  }
  if (!title.empty() && title != options_title)
    return FolderMenuStep::None;
  if (folder_title)
    *folder_title = options_title;
  active_menu_title.swap(options_title);
  menu_until = now + kMenuBuildWindow;
  return FolderMenuStep::Start;
}

std::vector<FolderSummary> folder_list() {
  std::lock_guard<std::mutex> guard(folders_lock);
  return load_folders();
}

void pick_new_folder() {
  std::string title;
  {
    std::lock_guard<std::mutex> guard(folders_lock);
    if (!pick_title.empty() &&
        std::chrono::steady_clock::now() - pick_time <= kPickWindow)
      title = pick_title;
    pick_title.clear();
  }
  if (title.empty()) {
    LOG_WARN("[Folders] pick_new_folder: no pending pick_title");
    return;
  }
  LOG_INFO("[Folders] pick_new_folder for '%s'", title.c_str());
  handle_folder_uri(std::string(kUriPrefix) + "New&titleid=" + title);
  std::lock_guard<std::mutex> guard(folders_lock);
  const int index = folder_of(load_folders(), title);
  if (index >= 0) {
    rename_index = index;
    rename_time = std::chrono::steady_clock::now();
    keyboard_request = true;
    keyboard_retries = 0;
    keyboard_delay = kNewFolderKeyboardFrames;
    keyboard_title = "Folder Name";
    keyboard_search = false;
  }
  close_pages = 1;
  close_wait = 0;
}

void request_search_keyboard(const std::string &current) {
  {
    std::lock_guard<std::mutex> guard(search_lock);
    search_initial = current;
    search_result.clear();
    search_state = -1;
  }
  keyboard_title = "Search";
  keyboard_search = true;
  keyboard_retries = 0;
  keyboard_delay = 0;
  keyboard_request = true;
}

int take_search_result(std::string &text) {
  std::lock_guard<std::mutex> guard(search_lock);
  const int state = search_state;
  if (state >= 0) {
    text = search_result;
    search_state = -1;
  }
  return state;
}

void close_folder_pages(int pages) {
  close_pages = pages;
  close_wait = 0;
}

void folder_draft_begin(int slot) {
  std::lock_guard<std::mutex> guard(folders_lock);
  const std::vector<Folder> folders = load_folders();
  const std::string title = pick_title;
  if (title.empty() ||
      std::chrono::steady_clock::now() - pick_time > kPickWindow || slot < 0 ||
      static_cast<size_t>(slot) >= folders.size()) {
    draft.active = false;
    return;
  }
  const Folder &folder = folders[slot];
  if (draft.active && draft.slot == slot && draft.folder == folder.name &&
      draft.added == title && draft.titles.size() == folder.titles.size() + 1)
    return;

  draft = FolderDraftView{};
  draft.active = true;
  draft.slot = slot;
  draft.folder = folder.name;
  draft.added = title;
  draft.titles.push_back(title);
  for (const std::string &member : folder.titles)
    if (member != title)
      draft.titles.push_back(member);
}

FolderDraftView folder_draft() {
  std::lock_guard<std::mutex> guard(folders_lock);
  return draft;
}

int folder_draft_swap(int slot, int delta) {
  std::lock_guard<std::mutex> guard(folders_lock);
  const int count = static_cast<int>(draft.titles.size());
  const int target = slot + delta;
  if (!draft.active || slot < 0 || slot >= count || target < 0 ||
      target >= count)
    return -1;
  std::swap(draft.titles[slot], draft.titles[target]);
  return target;
}

bool folder_draft_commit() {
  std::lock_guard<std::mutex> guard(folders_lock);
  if (!draft.active)
    return false;
  std::vector<Folder> folders = load_folders();
  int index = -1;
  for (size_t i = 0; i < folders.size(); ++i)
    if (index < 0 && folders[i].name == draft.folder)
      index = static_cast<int>(i);
  draft.active = false;
  if (index < 0)
    return false;

  std::vector<std::string> titles;
  for (const std::string &title : draft.titles)
    if (valid_title(title) && titles.size() < kMaxTitles &&
        std::find(titles.begin(), titles.end(), title) == titles.end())
      titles.push_back(title);
  for (size_t i = 0; i < folders.size(); ++i)
    if (static_cast<int>(i) != index)
      for (const std::string &title : titles)
        std::erase(folders[i].titles, title);
  folders[index].titles = titles;
  std::erase_if(folders,
                [](const Folder &folder) { return folder.titles.empty(); });
  pick_title.clear();
  if (!save_folders(folders))
    return false;
  folders_changed();
  return true;
}

void run_pending_folder_edit() {
  run_folder_sync_fallback();
  run_page_closing();
  run_keyboard_request();
  run_keyboard_events();
  run_go_home();
}

void folder_note_spaces(const std::string &text) {
  const size_t gap = text.find(' ');
  if (gap == std::string::npos)
    return;
  const std::string space = text.substr(0, gap);
  const char mark = space == "media" ? 'm' : space == "game" ? 'g' : 0;
  if (!mark)
    return;
  std::lock_guard<std::mutex> guard(spaces_lock);
  size_t at = gap + 1;
  while (at < text.size()) {
    size_t end = text.find(',', at);
    if (end == std::string::npos)
      end = text.size();
    const std::string title = text.substr(at, end - at);
    if (valid_title(title))
      title_spaces[title] = mark;
    at = end + 1;
  }
}

bool folder_matches_pick(const FolderSummary &folder) {
  std::string title;
  {
    std::lock_guard<std::mutex> guard(folders_lock);
    title = pick_title;
  }
  std::lock_guard<std::mutex> guard(spaces_lock);
  const auto mine = title_spaces.find(title);
  if (mine == title_spaces.end())
    return true;
  for (const std::string &member : folder.titles) {
    const auto theirs = title_spaces.find(member);
    if (theirs != title_spaces.end())
      return theirs->second == mine->second;
  }
  return true;
}

bool close_settings_page() { return false; }

bool settings_page_open() { return g_ui.active_page != toolbox::Page::None; }

} // namespace max::shellui::folders

#endif
