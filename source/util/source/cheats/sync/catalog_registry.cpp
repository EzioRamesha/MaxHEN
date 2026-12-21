#include "cheats/sync/cheat_catalog_registry.hpp"

#include <cstring>

namespace max::cheats::sync {

const ICheatCatalog &hen_cheats_collection();
const ICheatCatalog &etahen_ps5_cheats();
const ICheatCatalog &goldhen_cheats();
const ICheatCatalog &hen_ppsa_cheats();
const ICheatCatalog &ps_game_patch_catalog();

const ICheatCatalog &CheatCatalogRegistry::primary() {
  return hen_cheats_collection();
}

const ICheatCatalog *CheatCatalogRegistry::find(const char *id) {
  if (!id || !id[0]) {
    return &primary();
  }
  const ICheatCatalog *const kCatalogs[] = {
      &hen_cheats_collection(), &etahen_ps5_cheats(), &goldhen_cheats(),
      &hen_ppsa_cheats(),       &ps_game_patch_catalog(),
  };
  for (const ICheatCatalog *cat : kCatalogs) {
    if (std::strcmp(id, cat->id()) == 0) {
      return cat;
    }
  }
  return nullptr;
}

} // namespace max::cheats::sync
