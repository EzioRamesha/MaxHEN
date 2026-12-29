#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace max::daemon::crashsym {

struct ElfSymbol {
  uint64_t addr = 0;
  uint64_t size = 0;
  std::string name;
};

struct SymbolicationResult {
  bool matched = false;
  uint64_t input_addr = 0;
  std::string module_name;
  std::string symbol_name;
  uint64_t offset = 0;
};

bool parse_elf64_symbols(const uint8_t *elf, size_t len,
                         std::vector<ElfSymbol> &out);
SymbolicationResult resolve_address(const std::vector<ElfSymbol> &syms,
                                    const std::string &module_name,
                                    uint64_t offset_addr);

std::vector<std::string> list_crash_files();
std::vector<std::string> list_elf_modules();
std::vector<SymbolicationResult> symbolicate_text(const std::string &module_path,
                                                  uint64_t base_addr,
                                                  const std::string &dump_text);

} // namespace max::daemon::crashsym
