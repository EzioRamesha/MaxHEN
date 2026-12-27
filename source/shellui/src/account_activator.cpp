/* Copyright (C) 2025 MaxHEN / LightningMods

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any
later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; see the file COPYING. If not, see
<http://www.gnu.org/licenses/>.  */

#include "../include/account_activator.h"
#include "auth_dat.h"
#include "config_dat.h"
#include "external_symbols.hpp"
#include <max/ipc_client.hpp>
#include <max/reg_entity.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>


Activator::Activator(bool skip_userservice_init) : currentUser{}
{
    currentUser.account_number = -1;

    if (!skip_userservice_init)
    {
        int ret = sceUserServiceInitialize(NULL);

        if (ret)
        {
            LOG_ERROR("Error sceUserServiceInitialize");
            return;
        }
    }

    //
    // Get current logged user
    //
    int user_id = -1;
    char username[100] = {0};
    if (sceUserServiceGetForegroundUser(&user_id) != 0)
    {
        LOG_ERROR("Error sceUserServiceGetForegroundUser");
        return;
    }
    currentUser.user_id = user_id;
    currentUser.account_number = GetRegistryFromUserId(user_id);

    if (currentUser.account_number == -1)
    {
        LOG_ERROR("Invalid foreground user id %d, aborting...", user_id);
        return;    
    }

    if (!GetAccountID(currentUser.account_number, currentUser.accountID))
    {
        LOG_ERROR("Error sceRegMgrGetBin(account id)");
        currentUser.account_number = -1;
        return;
    }

    // The username is needed only when an offline account has no account ID
    // and MaxHEN must generate one. Do not make an already activated account
    // unreadable merely because its display name lookup failed.
    if (sceUserServiceGetUserName(user_id, username, sizeof(username)) == 0)
        currentUser.Username = std::string(username);
    else if (currentUser.accountID == 0)
    {
        LOG_ERROR("Error sceUserServiceGetUserName");
        currentUser.account_number = -1;
        return;
    }

    GetAccountType(currentUser.account_number, currentUser.AccountType);

    LOG_DEBUG("Current user => %s", currentUser.Username.c_str());
    LOG_DEBUG("Account register number => %d", currentUser.account_number);
    LOG_DEBUG("User Account ID => %lx", currentUser.accountID);
    LOG_DEBUG("AccountType => %s", currentUser.AccountType);
    LOG_DEBUG("Account Flags => %d", GetAccountFlags(currentUser.account_number));
    
    if (!skip_userservice_init)
    {
        sceUserServiceTerminate();
    }
}


int32_t Activator::GetRegistryFromUserId(int32_t user_id)
{
    // Registry account slots are 1..16. Match the foreground user id exactly,
    // as kylin-core does, instead of relying on a potentially ambiguous
    // username prefix match.
    for (int32_t i = 1; i <= 16; ++i)
    {
        int32_t registry_user_id = -1;
        int reg_number = GetEntityNumber(i, USER_ID_ENTITY_NUMBER,
                                         USER_ID_ENTITY_NUMBER_2);
        if (sceRegMgrGetInt_hook(reg_number, &registry_user_id) == 0 &&
            registry_user_id == user_id)
        {
            return i;
        }
    }

    return -1;
}


bool Activator::GetAccountID(uint32_t account_number, uint64_t& account_id)
{
    int n = GetEntityNumber(account_number, ACCOUNT_ID_ENTITY_NUMBER, ACCOUNT_ID_ENTITY_NUMBER_2);
    account_id = 0;

    return sceRegMgrGetBin(n, &account_id, sizeof(account_id)) == 0;
}


bool Activator::SetAccountID(uint32_t account_number, uint64_t AccountID)
{
    int n = GetEntityNumber(account_number, ACCOUNT_ID_ENTITY_NUMBER, ACCOUNT_ID_ENTITY_NUMBER_2);

    return sceRegMgrSetBin(n, &AccountID, sizeof(uint64_t)) == 0;
}


bool Activator::SetAccountType(uint32_t account_number, char* AccountType)
{
    int n = GetEntityNumber(account_number, ACCOUNT_TYPE_ENTITY_NUMBER, ACCOUNT_TYPE_ENTITY_NUMBER_2);
    
    return sceRegMgrSetStr(n, AccountType, ACCOUNT_TYPE_MAX) == 0;
}


uint32_t Activator::GetAccountType(uint32_t account_number, char* account_type)
{
    int n = GetEntityNumber(account_number, ACCOUNT_TYPE_ENTITY_NUMBER, ACCOUNT_TYPE_ENTITY_NUMBER_2);

    return sceRegMgrGetStr(n, account_type, ACCOUNT_TYPE_MAX);
}


uint32_t Activator::GetAccountFlags(uint32_t account_number)
{
    int n = GetEntityNumber(account_number, ACCOUNT_ENTITY_FLAGS_NUMBER, ACCOUNT_ENTITY_FLAGS_NUMBER_2);
    int val = 0;

    sceRegMgrGetInt_hook(n, &val);

    return val;
}

bool Activator::SetAccountFlags(uint32_t account_number, uint32_t Flags)
{
    int n = GetEntityNumber(account_number, ACCOUNT_ENTITY_FLAGS_NUMBER, ACCOUNT_ENTITY_FLAGS_NUMBER_2);
    return sceRegMgrSetInt(n, Flags) == 0;
}




bool Activator::IsNotActivated()
{
    return currentUser.accountID == 0;
}

bool Activator::Activate()
{
    if (!Valid())
        return false;

    if (IsNotActivated())
    {
        uint64_t accountID = GenerateAccountID(currentUser.Username.c_str());
        char account_type[ACCOUNT_TYPE_MAX] = "np";
        uint32_t flags = 4098;

        if (accountID == 0 ||
            !SetAccountID(currentUser.account_number, accountID) ||
            !SetAccountType(currentUser.account_number, account_type) ||
            !SetAccountFlags(currentUser.account_number, flags))
            return false;
        
        //
        // Update it
        //
        currentUser.accountID = accountID;
        memcpy(currentUser.AccountType, account_type, ACCOUNT_TYPE_MAX);

        return true;
    }

    return false;
}


uint64_t Activator::GenerateAccountID(const char* username)
{
    uint64_t base = 0x5EAF00D / 0xCA7F00D;
    if (*username) 
    {
        do 
        {
            base = 0x100000001B3 * (base ^ *username++);
        } while (*username);
    }

    return base;
}

int Activator::GetEntityNumber(int a, int d, int e)
{
    return max_reg_entity_number(a, d, e);
}

namespace {

constexpr uint32_t kRegSlotStride = 0x10000;
constexpr int kRegKeyEmail = 125830656;
constexpr int kRegKeyNpEnv = 125874183;
constexpr int kRegKeyOnlineId = 125874188;
constexpr int kRegKeyCountry = 125874190;
constexpr int kRegKeyLanguage = 125874191;
constexpr int kRegKeyLocale = 125874192;
constexpr int kRegKeyFlag1 = 125830144;
constexpr int kRegKeyFlag2 = 125831168;
constexpr int kRegKeyFlag3 = 125831424;
constexpr int kRegKeyFlag5c = 125832960;
constexpr int kRegKeyField1f4 = 125874194;
constexpr int kRegKeySigninFlag = 125874185;
constexpr int kRegKeyField1fc = 125874186;
constexpr int kRegKeyNpA4 = 125830912;
constexpr int kRegKeyNpB4 = 125831936;
constexpr int kRegKeyNpD0 = 125832704;
constexpr int kRegKeyNpD4 = 125882625;
constexpr int kRegKeyNpDc = 125854723;
constexpr int kRegKeyNpF4 = 125833216;
constexpr int kRegKeyExt1100 = 125874189;
constexpr int kRegKeyExt1141 = 125874193;
constexpr int kRegKeyExt114c = 125874195;

void patch_cfg_str(unsigned char *buf, int offset, const char *str,
                   size_t max_len) {
  std::memset(buf + offset, 0, max_len);
  size_t len = std::strlen(str);
  if (len >= max_len)
    len = max_len - 1;
  std::memcpy(buf + offset, str, len);
}

bool write_blob_file(const char *path, const unsigned char *data, size_t len) {
  const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd >= 0) {
    const ssize_t w = ::write(fd, data, len);
    ::close(fd);
    if (w == static_cast<ssize_t>(len))
      return true;
  }
  const int direct_err = errno;
  constexpr const char *kShelluiStage = "/user/data/MaxHEN/.np_stage.bin";
  constexpr const char *kDaemonStage = "/data/MaxHEN/.np_stage.bin";
  const int sfd = ::open(kShelluiStage, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (sfd < 0) {
    LOG_ERROR("[Activator] Direct open(%s) failed (%d: %s) and stage open(%s) failed (%d)",
              path, direct_err, std::strerror(direct_err), kShelluiStage, errno);
    return false;
  }
  const ssize_t sw = ::write(sfd, data, len);
  ::close(sfd);
  if (sw != static_cast<ssize_t>(len)) {
    (void)::unlink(kShelluiStage);
    return false;
  }
  const IPC_Ret ret = IPC_Client::get_instance(false).copy_file(kDaemonStage, path);
  (void)::unlink(kShelluiStage);
  if (ret != IPC_Ret::NO_ERROR) {
    LOG_ERROR("[Activator] IPC copy_file(%s -> %s) failed (ret=%d)",
              kDaemonStage, path, static_cast<int>(ret));
    return false;
  }
  return true;
}

int write_np_registry_slot(const unsigned char *cfg, uint32_t off) {
  if (cfg[0x108] != 0)
    sceRegMgrSetStr(static_cast<int>(kRegKeyEmail + off),
                    reinterpret_cast<const char *>(cfg + 0x108), 65);
  sceRegMgrSetStr(static_cast<int>(kRegKeyNpEnv + off),
                  reinterpret_cast<const char *>(cfg + 0x177), 17);
  sceRegMgrSetStr(static_cast<int>(kRegKeyOnlineId + off),
                  reinterpret_cast<const char *>(cfg + 0x1AD), 17);
  sceRegMgrSetStr(static_cast<int>(kRegKeyCountry + off),
                  reinterpret_cast<const char *>(cfg + 0x1BE), 3);
  sceRegMgrSetStr(static_cast<int>(kRegKeyLanguage + off),
                  reinterpret_cast<const char *>(cfg + 0x1C1), 6);
  sceRegMgrSetStr(static_cast<int>(kRegKeyLocale + off),
                  reinterpret_cast<const char *>(cfg + 0x1C7), 36);

  int32_t val = 0;
  std::memcpy(&val, cfg + 0x48, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyFlag1 + off), val);
  std::memcpy(&val, cfg + 0x50, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyFlag2 + off), val);
  std::memcpy(&val, cfg + 0x4C, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyFlag3 + off), val);
  std::memcpy(&val, cfg + 0x5C, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyFlag5c + off), val);
  std::memcpy(&val, cfg + 0x1F4, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyField1f4 + off), val);
  std::memcpy(&val, cfg + 0x1F8, 4);
  const int ret = sceRegMgrSetInt(static_cast<int>(kRegKeySigninFlag + off), val);
  std::memcpy(&val, cfg + 0x1FC, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyField1fc + off), val);

  std::memcpy(&val, cfg + 0xA4, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyNpA4 + off), val);
  std::memcpy(&val, cfg + 0xB4, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyNpB4 + off), val);
  std::memcpy(&val, cfg + 0xD0, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyNpD0 + off), val);
  std::memcpy(&val, cfg + 0xD4, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyNpD4 + off), val);
  std::memcpy(&val, cfg + 0xDC, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyNpDc + off), val);
  std::memcpy(&val, cfg + 0xF4, 4);
  sceRegMgrSetInt(static_cast<int>(kRegKeyNpF4 + off), val);

  if (cfg[0x1100] != 0)
    sceRegMgrSetStr(static_cast<int>(kRegKeyExt1100 + off),
                    reinterpret_cast<const char *>(cfg + 0x1100), 65);
  if (cfg[0x1141] != 0)
    sceRegMgrSetStr(static_cast<int>(kRegKeyExt1141 + off),
                    reinterpret_cast<const char *>(cfg + 0x1141), 11);
  if (cfg[0x114C] != 0)
    sceRegMgrSetStr(static_cast<int>(kRegKeyExt114c + off),
                    reinterpret_cast<const char *>(cfg + 0x114C), 65);
  return ret;
}

} // namespace

bool Activator::IsFakeSignedIn()
{
  if (!Valid() || currentUser.accountID == 0 || currentUser.account_number < 1)
    return false;
  const uint32_t slot_off =
      static_cast<uint32_t>(currentUser.account_number - 1) * kRegSlotStride;
  int signin_flag = 0;
  char online_id[17] = {};
  if (sceRegMgrGetInt_hook(static_cast<long>(kRegKeySigninFlag + slot_off),
                           &signin_flag) != 0) {
    sceRegMgrGetInt_hook(kRegKeySigninFlag, &signin_flag);
  }
  if (sceRegMgrGetStr(static_cast<int>(kRegKeyOnlineId + slot_off), online_id,
                      sizeof(online_id)) != 0 ||
      online_id[0] == '\0') {
    sceRegMgrGetStr(kRegKeyOnlineId, online_id, sizeof(online_id));
  }
  return signin_flag == 0x02 && online_id[0] != '\0';
}

bool Activator::FakeSignIn()
{
  if (!Valid() || currentUser.user_id < 0 || currentUser.accountID == 0)
    return false;
  if (IsFakeSignedIn())
    return true;

  struct RegionInfo {
    const char *country;
    const char *lang;
    const char *locale;
  } region{"us", "en", "en-US"};

  int sys_lang = 1;
  if (sceSystemServiceParamGetInt &&
      sceSystemServiceParamGetInt(1, &sys_lang) == 0) {
    switch (sys_lang) {
    case 0: region = {"jp", "ja", "ja-JP"}; break;
    case 1: region = {"us", "en", "en-US"}; break;
    case 2: region = {"fr", "fr", "fr-FR"}; break;
    case 3: region = {"es", "es", "es-ES"}; break;
    case 4: region = {"de", "de", "de-DE"}; break;
    case 5: region = {"it", "it", "it-IT"}; break;
    case 6: region = {"nl", "nl", "nl-NL"}; break;
    case 7: region = {"pt", "pt", "pt-PT"}; break;
    case 8: region = {"ru", "ru", "ru-RU"}; break;
    case 9: region = {"kr", "ko", "ko-KR"}; break;
    case 10: region = {"tw", "zh", "zh-TW"}; break;
    case 11: region = {"cn", "zh", "zh-CN"}; break;
    case 12: region = {"fi", "fi", "fi-FI"}; break;
    case 13: region = {"se", "sv", "sv-SE"}; break;
    case 14: region = {"dk", "da", "da-DK"}; break;
    case 15: region = {"no", "no", "no-NO"}; break;
    case 16: region = {"pl", "pl", "pl-PL"}; break;
    case 17: region = {"br", "pt", "pt-BR"}; break;
    case 18: region = {"gb", "en", "en-GB"}; break;
    case 19: region = {"tr", "tr", "tr-TR"}; break;
    case 20: region = {"mx", "es", "es-MX"}; break;
    case 21: region = {"sa", "ar", "ar-SA"}; break;
    case 22: region = {"ca", "fr", "fr-CA"}; break;
    case 23: region = {"cz", "cs", "cs-CZ"}; break;
    case 24: region = {"hu", "hu", "hu-HU"}; break;
    case 25: region = {"gr", "el", "el-GR"}; break;
    case 26: region = {"ro", "ro", "ro-RO"}; break;
    case 27: region = {"th", "th", "th-TH"}; break;
    case 28: region = {"vn", "vi", "vi-VN"}; break;
    case 29: region = {"id", "id", "id-ID"}; break;
    }
  }

  std::vector<unsigned char> cfg(config_dat, config_dat + sizeof(config_dat));
  patch_cfg_str(cfg.data(), 0x1BE, region.country, 3);
  patch_cfg_str(cfg.data(), 0x1C1, region.lang, 6);
  patch_cfg_str(cfg.data(), 0x1C7, region.locale, 36);

  const char *uname = currentUser.Username.empty()
                          ? "MaxHENUser"
                          : currentUser.Username.c_str();
  patch_cfg_str(cfg.data(), 0x04, uname, 17);
  std::memcpy(cfg.data() + 0x100, &currentUser.accountID, 8);
  patch_cfg_str(cfg.data(), 0x1AD, uname, 17);

  char np_email[65] = {};
  std::snprintf(np_email, sizeof(np_email), "%.16s@a8.%.2s.np.playstation.net",
                uname, region.country);
  patch_cfg_str(cfg.data(), 0x108, np_email, 65);
  patch_cfg_str(cfg.data(), 0x1100, np_email, 65);

  char path[256] = {};
  const unsigned uid = static_cast<unsigned>(currentUser.user_id);
  std::snprintf(path, sizeof(path), "/system_data/priv/home/%x/np", uid);
  (void)::mkdir(path, 0755);
  std::snprintf(path, sizeof(path), "/system_data/priv/home/%x/np/auth.dat", uid);
  if (!write_blob_file(path, auth_dat, sizeof(auth_dat))) {
    LOG_ERROR("[Activator] Failed writing %s", path);
    return false;
  }
  std::snprintf(path, sizeof(path), "/system_data/priv/home/%x/config.dat", uid);
  if (!write_blob_file(path, cfg.data(), cfg.size())) {
    LOG_ERROR("[Activator] Failed writing %s", path);
    return false;
  }

  int rc = write_np_registry_slot(cfg.data(), 0);
  if (currentUser.account_number > 1) {
    rc |= write_np_registry_slot(
        cfg.data(), static_cast<uint32_t>(currentUser.account_number - 1) *
                        kRegSlotStride);
  }
  if (rc != 0) {
    LOG_ERROR("[Activator] NP registry update failed (rc=%d)", rc);
    return false;
  }
  LOG_INFO("[Activator] NP Fake Sign-In applied for user=%s (%s)", uname,
           region.locale);
  return true;
}
