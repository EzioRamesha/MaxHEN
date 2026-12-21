#include "cheats/sync/i_cheat_catalog.hpp"

#include <cstddef>

namespace max::cheats::sync {
namespace {

/**
 * Only translation unit allowed to name the community collection.
 * Sync / mirrors / git never include this file's internals.
 */
class HenCheatsCollection final : public ICheatCatalog {
public:
  const char *id() const override { return "hen-cheats-collection"; }
  const char *default_branch() const override { return "master"; }

  const char *slug_for(CheatMirrorId mirror) const override {
    if (mirror == CheatMirrorId::Cnb) {
      return "PS5-xiexiyu/CN-Cheats-Collection";
    }
    return "TeeKay87/HEN-Cheats-Collection";
  }

  const char *const *flatten_roots(size_t *count) const override {
    static const char *const kRoots[] = {"cheats"};
    if (count) {
      *count = 1;
    }
    return kRoots;
  }
};

class CommunityCheatRepo final : public ICheatCatalog {
public:
  CommunityCheatRepo(const char *id, const char *branch, const char *slug,
                     const char *root)
      : id_(id), branch_(branch), slug_(slug), root_(root) {}
  const char *id() const override { return id_; }
  const char *default_branch() const override { return branch_; }
  const char *slug_for(CheatMirrorId) const override { return slug_; }
  const char *const *flatten_roots(size_t *count) const override {
    if (!root_ || !root_[0]) {
      if (count)
        *count = 0;
      return nullptr;
    }
    if (count)
      *count = 1;
    return &root_;
  }

private:
  const char *id_;
  const char *branch_;
  const char *slug_;
  const char *root_;
};

} // namespace

const ICheatCatalog &hen_cheats_collection() {
  static const HenCheatsCollection kInstance;
  return kInstance;
}

const ICheatCatalog &etahen_ps5_cheats() {
  static const CommunityCheatRepo kInstance("etahen-ps5-cheats", "main",
                                            "etaHEN/PS5_Cheats", "");
  return kInstance;
}

const ICheatCatalog &goldhen_cheats() {
  static const CommunityCheatRepo kInstance(
      "goldhen-cheats", "main", "GoldHEN/GoldHEN_Cheat_Repository", "");
  return kInstance;
}

const ICheatCatalog &hen_ppsa_cheats() {
  static const CommunityCheatRepo kInstance(
      "hen-ppsa-cheats", "main", "RDX-Sci01/HEN-PPSA-Cheats", "cheats");
  return kInstance;
}

} // namespace max::cheats::sync
