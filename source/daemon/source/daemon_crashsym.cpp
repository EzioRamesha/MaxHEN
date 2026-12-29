#include "daemon_crashsym.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <sys/stat.h>

namespace max::daemon::crashsym {
namespace {

uint16_t rd16(const uint8_t *p) {
  return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
uint32_t rd32(const uint8_t *p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}
uint64_t rd64(const uint8_t *p) {
  return static_cast<uint64_t>(rd32(p)) |
         (static_cast<uint64_t>(rd32(p + 4)) << 32);
}

void scan_elf_dir(const std::string &dir_path, std::vector<std::string> &out) {
  DIR *d = ::opendir(dir_path.c_str());
  if (!d) return;
  struct dirent *ent = nullptr;
  while ((ent = ::readdir(d)) != nullptr) {
    std::string nm(ent->d_name);
    if (nm.size() > 4 && nm.substr(nm.size() - 4) == ".elf") {
      out.push_back(dir_path + "/" + nm);
    }
  }
  ::closedir(d);
}

} // namespace

bool parse_elf64_symbols(const uint8_t *elf, size_t len,
                         std::vector<ElfSymbol> &out) {
  out.clear();
  if (!elf || len < 64) return false;
  if (elf[0] != 0x7f || elf[1] != 'E' || elf[2] != 'L' || elf[3] != 'F' ||
      elf[4] != 2) {
    return false;
  }
  const uint64_t e_shoff = rd64(elf + 40);
  const uint16_t e_shentsize = rd16(elf + 58);
  const uint16_t e_shnum = rd16(elf + 60);
  if (e_shoff == 0 || e_shentsize < 64 || e_shnum == 0 ||
      e_shoff + static_cast<uint64_t>(e_shnum) * e_shentsize > len) {
    return false;
  }

  for (uint16_t i = 0; i < e_shnum; i++) {
    const uint8_t *sh = elf + e_shoff + static_cast<size_t>(i) * e_shentsize;
    const uint32_t sh_type = rd32(sh + 4);
    if (sh_type != 2 /*SHT_SYMTAB*/ && sh_type != 11 /*SHT_DYNSYM*/) {
      continue;
    }
    const uint64_t sym_off = rd64(sh + 24);
    const uint64_t sym_sz = rd64(sh + 32);
    const uint32_t str_idx = rd32(sh + 40);
    const uint64_t sym_entsz = rd64(sh + 56);
    if (str_idx >= e_shnum || sym_entsz < 24 ||
        sym_off + sym_sz > len) {
      continue;
    }
    const uint8_t *str_sh =
        elf + e_shoff + static_cast<size_t>(str_idx) * e_shentsize;
    const uint64_t str_off = rd64(str_sh + 24);
    const uint64_t str_sz = rd64(str_sh + 32);
    if (str_off + str_sz > len) continue;

    const char *strtab = reinterpret_cast<const char *>(elf + str_off);
    const size_t count = static_cast<size_t>(sym_sz / sym_entsz);
    for (size_t s = 0; s < count; s++) {
      const uint8_t *sym = elf + sym_off + s * static_cast<size_t>(sym_entsz);
      const uint32_t st_name = rd32(sym);
      const uint8_t st_info = sym[4];
      const uint8_t st_type = st_info & 0x0f;
      const uint64_t st_value = rd64(sym + 8);
      const uint64_t st_size = rd64(sym + 16);
      if (st_value == 0 || st_name >= str_sz) continue;
      if (st_type != 2 /*STT_FUNC*/ && st_type != 0 /*STT_NOTYPE*/) continue;
      const char *nm = strtab + st_name;
      const size_t max_len = static_cast<size_t>(str_sz - st_name);
      size_t nlen = 0;
      while (nlen < max_len && nm[nlen] != '\0') nlen++;
      if (nlen == 0) continue;
      out.push_back({st_value, st_size, std::string(nm, nlen)});
    }
  }

  std::sort(out.begin(), out.end(),
            [](const ElfSymbol &a, const ElfSymbol &b) {
              return a.addr < b.addr;
            });
  return !out.empty();
}

SymbolicationResult resolve_address(const std::vector<ElfSymbol> &syms,
                                    const std::string &module_name,
                                    uint64_t offset_addr) {
  SymbolicationResult res;
  res.input_addr = offset_addr;
  res.module_name = module_name;
  if (syms.empty()) return res;

  auto it = std::upper_bound(
      syms.begin(), syms.end(), offset_addr,
      [](uint64_t val, const ElfSymbol &s) { return val < s.addr; });
  if (it == syms.begin()) return res;
  --it;
  if (it->size > 0 && offset_addr >= it->addr + it->size) {
    if (offset_addr - it->addr > 0x10000) return res;
  }
  res.matched = true;
  res.symbol_name = it->name;
  res.offset = offset_addr - it->addr;
  return res;
}

std::vector<std::string> list_crash_files() {
  std::vector<std::string> out;
  DIR *d = ::opendir("/data/MaxHEN/crashes");
  if (!d) return out;
  struct dirent *ent = nullptr;
  while ((ent = ::readdir(d)) != nullptr) {
    std::string nm(ent->d_name);
    if (nm == "." || nm == "..") continue;
    out.push_back("/data/MaxHEN/crashes/" + nm);
  }
  ::closedir(d);
  std::sort(out.rbegin(), out.rend());
  return out;
}

std::vector<std::string> list_elf_modules() {
  std::vector<std::string> out;
  scan_elf_dir("/data/MaxHEN/bin", out);
  scan_elf_dir("/data/pldmgr/payloads", out);
  return out;
}

std::vector<SymbolicationResult> symbolicate_text(const std::string &module_path,
                                                  uint64_t base_addr,
                                                  const std::string &dump_text) {
  std::vector<SymbolicationResult> results;
  std::vector<ElfSymbol> syms;
  std::ifstream ifs(module_path, std::ios::binary | std::ios::ate);
  if (ifs.is_open()) {
    const std::streamsize sz = ifs.tellg();
    if (sz > 64 && sz < 64 * 1024 * 1024) {
      ifs.seekg(0, std::ios::beg);
      std::vector<uint8_t> buf(static_cast<size_t>(sz));
      if (ifs.read(reinterpret_cast<char *>(buf.data()), sz)) {
        (void)parse_elf64_symbols(buf.data(), buf.size(), syms);
      }
    }
  }

  const size_t sl = module_path.rfind('/');
  const std::string mod_name =
      (sl == std::string::npos) ? module_path : module_path.substr(sl + 1);

  for (size_t i = 0; i + 2 < dump_text.size(); i++) {
    if (dump_text[i] == '0' &&
        (dump_text[i + 1] == 'x' || dump_text[i + 1] == 'X')) {
      size_t j = i + 2;
      uint64_t val = 0;
      size_t digits = 0;
      while (j < dump_text.size() && std::isxdigit(static_cast<unsigned char>(dump_text[j])) &&
             digits < 16) {
        char c = dump_text[j];
        uint64_t nib = (c >= '0' && c <= '9')
                           ? static_cast<uint64_t>(c - '0')
                           : static_cast<uint64_t>(std::tolower(static_cast<unsigned char>(c)) - 'a' + 10);
        val = (val << 4) | nib;
        digits++;
        j++;
      }
      if (digits >= 4) {
        uint64_t rel = (base_addr > 0 && val >= base_addr) ? (val - base_addr) : val;
        SymbolicationResult r = resolve_address(syms, mod_name, rel);
        r.input_addr = val;
        results.push_back(std::move(r));
      }
      i = j;
    }
  }
  return results;
}

} // namespace max::daemon::crashsym
