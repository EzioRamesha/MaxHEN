/* Copyright (C) 2025 MaxHEN / LightningMods — P0 split. */


#include "hooked_funcs.hpp"
#include "ipc.hpp"
#include "external_symbols.hpp"
#include "folders.hpp"
#include "toolbox_i18n.hpp"
#include <max/platform.h>
#include <max/proc_query.h>
#include <max/system_tmp.h>
#include <string>
#include <fstream>
#include <sys/stat.h>

#include "shellui_state.hpp"
#include <cstring>

void save_appid(int value, const char* filename) {
    mkdir(MAX_SYSTEM_TMP_ROOT, 0777);
    std::ofstream file(filename);
    file << value;
}

int LaunchApp(MonoString* titleId, uint64_t* args, int argsSize, LaunchAppParam *param){
  auto &rt = max::shellui::runtime();
  const auto orig = rt.hooks.launch_app;
  if (!shellui_hooks_are_ready())
    return orig ? orig(titleId, args, argsSize, param) : -1;

#if 1
   if(!if_exists(MAX_SYSTEM_TMP_PATCH_PLUGIN)) {
      LOG_DEBUG("patch payload not running .. returning with orig");
      int ret = orig ? orig(titleId, args, argsSize, param) : -1;
      if (ret < 0) {
         notify("notify.app.launch_failed", ret);
         return ret;
      }

      rt.app_launched = true;
      return ret;

   }
#endif
  const char *tid_utf8 = (titleId && mono_string_to_utf8) ? mono_string_to_utf8(titleId) : nullptr;
  const char *tid_str = tid_utf8 ? tid_utf8 : "(null)";
  LOG_DEBUG("LaunchApp called with titleId: %s, argsSize: %d, param->size: %d",
            tid_str, argsSize, param ? param->size : -1);
  notify("notify.app.launching", tid_str);
  if (tid_utf8 && mono_free)
    mono_free((void *)tid_utf8);

  int ret = orig ? orig(titleId, args, argsSize, param) : -1;
  if (ret < 0) {
    notify("notify.app.launch_failed", ret);
    return ret;
  }

  rt.app_launched = true;

  notify("notify.app.launch_returned", ret);

  save_appid(ret, MAX_SYSTEM_TMP_APP_LAUNCHED);
  return ret;

}

int sceRegMgrGetInt_hook(long regid, int* out_val){
  if (!shellui_hooks_are_ready()) {
    int original_ret = 0;
    if (!__sys_regmgr_call ||
        __sys_regmgr_call(2, regid, &original_ret, out_val,
                          SCE_REGMGR_INT_SIZE))
      return SCE_REGMGR_ERROR_PRM_REGID;
    return original_ret;
  }

  const bool dis_tids = shellui_settings().display_tids;

  if(dis_tids && regid == SCE_REGMGR_ENT_KEY_DEVENV_TOOL_SHELLUI_disp_titleid){
    if (out_val) {
       *out_val = 1;
    }
    LOG_DEBUG("RegMGR lookup called for SHELLUI_disp_titleid, spoofing out_var to 1");
    return 0;
  }

  int ret = 0;
  if (!__sys_regmgr_call ||
      __sys_regmgr_call(2, regid, &ret, out_val, SCE_REGMGR_INT_SIZE)) {
    LOG_ERROR("sceRegMgrGetInt_hook: Failed to get regid 0x%lx, ret %d", regid, ret);
    ret = SCE_REGMGR_ERROR_PRM_REGID;
  }

  return ret;
}
static std::string extractTIDFromURI(const std::string& url) {
    const size_t fragment = url.find('#');
    const size_t end = std::min(fragment, url.size());
    for (const char *key : {"titleid=", "id="}) {
        size_t at = url.find('?');
        while (at < end) {
            const size_t start = at + 1;
            at = std::min(url.find('&', start), end);
            const size_t n = std::strlen(key);
            if (at - start == n + 9 &&
                strncasecmp(url.data() + start, key, n) == 0) {
                std::string title = url.substr(start + n, 9);
                bool ok = true;
                for (unsigned char c : title) {
                    if (!std::isalnum(c)) {
                        ok = false;
                        break;
                    }
                }
                if (ok)
                    return title;
            }
        }
    }
    return std::string();
}

void createJson_hook(MonoObject* inst, MonoObject* array, MonoString* id, MonoString* label, MonoString* actionUrl, MonoString* actionId, MonoString* messageId, MonoObject* subMenu, bool enable) {
    const auto orig = max::shellui::runtime().hooks.create_json;
    if (!shellui_hooks_are_ready()) {
        if (orig)
            orig(inst, array, id, label, actionUrl, actionId, messageId,
                 subMenu, enable);
        return;
    }

    std::string id_str = Mono_to_String(id);

    LOG_DEBUG("createJson_hook: %p id: %s, label: %s, actionUrl: %s, actionId: %s, messageId: %s", 
               static_cast<void *>(inst), id_str.c_str(), 
               Mono_to_String(label).c_str(), 
               Mono_to_String(actionUrl).c_str(), 
               Mono_to_String(actionId).c_str(), 
               Mono_to_String(messageId).c_str());

    if(!shellui_settings().maxhen_game_opts) {
        if (orig)
            orig(inst, array, id, label, actionUrl, actionId, messageId, subMenu, enable);
        return;
    }

    // Only extract and update titleId if one is found in the current URL
    std::string extracted_tid = extractTIDFromURI(Mono_to_String(actionUrl));
    if (!extracted_tid.empty() && extracted_tid != g_ui.current_menu_tid) {
        g_ui.current_menu_tid = extracted_tid;
        LOG_DEBUG("Updated menu titleId: %s", g_ui.current_menu_tid.c_str());
    }

    {
        std::string folder_tid;
        const auto step = max::shellui::folders::folder_menu_step(
            g_ui.current_menu_tid, &folder_tid);
        if (step == max::shellui::folders::FolderMenuStep::Drop)
            return;
        if (step == max::shellui::folders::FolderMenuStep::Start && orig) {
            MonoDomain *dom = (mono_domain_get && mono_domain_get()) ? mono_domain_get() : Root_Domain;
            if (dom) {
                orig(inst, array,
                     mono_string_new(dom, "MENU_ID_FOLDER_EDIT"),
                     mono_string_new(dom, "★ Edit Folder"),
                     mono_string_new(dom, ("MaxHEN?FolderEdit&titleid=" + folder_tid).c_str()),
                     actionId, nullptr, subMenu, enable);
                orig(inst, array,
                     mono_string_new(dom, "MENU_ID_FOLDER_RENAME"),
                     mono_string_new(dom, "★ Rename Folder"),
                     mono_string_new(dom, ("MaxHEN?FolderRename&titleid=" + folder_tid).c_str()),
                     actionId, nullptr, subMenu, enable);
                orig(inst, array,
                     mono_string_new(dom, "MENU_ID_FOLDER_DELETE"),
                     mono_string_new(dom, "★ Delete Folder"),
                     mono_string_new(dom, ("MaxHEN?FolderDelete&titleid=" + folder_tid).c_str()),
                     actionId, nullptr, subMenu, enable);
            }
            return;
        }
    }

    if (id_str == "MENU_ID_PLAY" || id_str == "MENU_ID_START") {
        max_bigapp_process_t proc{};
        app_info_t info{};
        if (max_resolve_running_bigapp(&proc) == 0 && proc.pid > 1 &&
            sceKernelGetAppInfo && sceKernelGetAppInfo(proc.pid, &info) == 0) {
            info.title_id[9] = '\0';
            if (!g_ui.current_menu_tid.empty() &&
                g_ui.current_menu_tid == info.title_id && orig) {
                MonoDomain *dom = (mono_domain_get && mono_domain_get()) ? mono_domain_get() : Root_Domain;
                if (dom) {
                    orig(inst, array, id,
                         mono_string_new(dom, "Close Game"),
                         mono_string_new(dom, "MaxHEN?CloseGame"),
                         actionId, messageId, subMenu, enable);
                    return;
                }
            }
        }
    }

    if(id_str == "MENU_ID_CHECK_PATCH"){  
      //createJson_hook: 8815fec90 id: MENU_ID_CHECK_PATCH, label: , actionUrl: pspatchcheck:check-for-update?titleid=CUSA01127, actionId: , messageId: msgid_check_update
        if (orig) {
            MonoDomain *dom = (mono_domain_get && mono_domain_get()) ? mono_domain_get() : Root_Domain;
            if (!dom) {
                orig(inst, array, id, label, actionUrl, actionId, messageId, subMenu, enable);
                return;
            }
            orig(inst, array,
                 mono_string_new(dom, "MENU_ID_PATCHES"),
                 mono_string_new(dom,
                                 toolbox_i18n::tr("patches.game_menu")),
                 mono_string_new(dom, "MaxHEN?Patches_not_open"),
                 actionId, nullptr, subMenu, enable);
            orig(inst, array,
                 mono_string_new(dom, "MENU_ID_CHEATS"),
                 mono_string_new(dom,
                                 toolbox_i18n::tr("cheats.game_menu")),
                 mono_string_new(dom, "MaxHEN?Cheats_not_open"),
                 actionId, nullptr, subMenu, enable);
            if (!g_ui.current_menu_tid.empty()) {
                orig(inst, array,
                     mono_string_new(dom, "MENU_ID_REMOVE_UPDATE"),
                     mono_string_new(dom, "★ Delete Update"),
                     mono_string_new(dom, ("psappinst:pat-uninstall?titleid=" + g_ui.current_menu_tid).c_str()),
                     actionId, nullptr, subMenu, enable);
                orig(inst, array,
                     mono_string_new(dom, "MENU_ID_GAME_HUB"),
                     mono_string_new(dom, "★ Go to Game Hub"),
                     mono_string_new(dom, ("psgamehub:main?titleId=" + g_ui.current_menu_tid).c_str()),
                     actionId, nullptr, subMenu, enable);
                orig(inst, array,
                     mono_string_new(dom, "MENU_ID_BACKUP_SAVE"),
                     mono_string_new(dom, "★ Backup Save"),
                     mono_string_new(dom, ("MaxHEN?BackupSave&titleid=" + g_ui.current_menu_tid).c_str()),
                     actionId, nullptr, subMenu, enable);
                orig(inst, array,
                     mono_string_new(dom, "MENU_ID_DUMP_GAME"),
                     mono_string_new(dom, "★ Dump Game"),
                     mono_string_new(dom, ("MaxHEN?DumpGame&titleid=" + g_ui.current_menu_tid).c_str()),
                     actionId, nullptr, subMenu, enable);
                if (max::shellui::folders::home_folders_active()) {
                    for (const auto &opt :
                         max::shellui::folders::folder_options(g_ui.current_menu_tid)) {
                        orig(inst, array,
                             mono_string_new(dom, opt.id.c_str()),
                             mono_string_new(dom, opt.label.c_str()),
                             mono_string_new(dom, opt.url.c_str()),
                             actionId, nullptr, subMenu, true);
                    }
                }
            }
        }
        return;
    }

    if (orig)
        orig(inst, array, id, label, actionUrl, actionId, messageId, subMenu, enable);
}
