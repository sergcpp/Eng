#include "PPMacro.h"

#include <cassert>

namespace glslx {

pp_macro_t *MacroTable::FindImpl(const std::string_view name) const {
    const uint32_t *slot = index_.Find(name);
    return slot != nullptr ? slots_[*slot].get() : nullptr;
}

bool MacroTable::IsIdentical(const pp_macro_t &lhs, const pp_macro_t &rhs) {
    if (lhs.is_function_like != rhs.is_function_like || lhs.params != rhs.params ||
        lhs.body.size() != rhs.body.size()) {
        return false;
    }
    for (size_t i = 0; i < lhs.body.size(); ++i) {
        if (lhs.body[i].type != rhs.body[i].type || lhs.body[i].text != rhs.body[i].text) {
            return false;
        }
    }
    return true;
}

MacroTable::eDefineResult MacroTable::Define(pp_macro_t macro) {
    if (const pp_macro_t *existing = Find(macro.name); existing != nullptr) {
        return IsIdentical(*existing, macro) ? eDefineResult::Identical : eDefineResult::Conflict;
    }

    macro.id = next_id_++;
    auto ptr = std::make_unique<pp_macro_t>(std::move(macro));
    const uint32_t slot = uint32_t(slots_.size());
    index_.Insert(std::string_view(ptr->name), slot);
    slots_.push_back(std::move(ptr));
    return eDefineResult::Added;
}

void MacroTable::Undef(const std::string_view name) {
    if (const uint32_t *slot = index_.Find(name); slot != nullptr) {
        index_.Erase(name);
        slots_[*slot].reset();
    }
}

uint32_t MacroTable::ChainPush(const uint32_t prev, const uint32_t macro_id) {
    chains_.emplace_back(macro_id, prev);
    return uint32_t(chains_.size());
}

bool MacroTable::ChainHas(const uint32_t node, const uint32_t macro_id) const {
    uint32_t curr = node;
    while (curr != 0) {
        assert(curr <= chains_.size());
        if (chains_[curr - 1].first == macro_id) {
            return true;
        }
        curr = chains_[curr - 1].second;
    }
    return false;
}

std::vector<const pp_macro_t *> MacroTable::All() const {
    std::vector<const pp_macro_t *> out;
    out.reserve(slots_.size());
    for (const auto &slot : slots_) {
        if (slot != nullptr) {
            out.push_back(slot.get());
        }
    }
    return out;
}
} // namespace glslx
