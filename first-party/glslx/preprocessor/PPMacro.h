#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "../HashMap32.h"
#include "PPLexer.h"

namespace glslx {

struct pp_macro_t {
    std::string name;
    std::vector<std::string> params;
    std::vector<pp_token_t> body; // whitespace normalized to single " " tokens, no leading/trailing trivia
    bool is_function_like = false;
    bool is_builtin = false; // __LINE__
    uint32_t id = 0;         // 1-based, identifies this macro in disable chains
};

// Macro storage plus the disable-chain arena used for C99-style self-reference suppression:
// every expansion appends a chain node, and lookup skips macros found in a token's chain.
class MacroTable {
    std::vector<std::unique_ptr<pp_macro_t>> slots_;
    HashMap32<std::string_view, uint32_t> index_;
    std::vector<std::pair<uint32_t, uint32_t>> chains_; // (macro id, previous node index), node 0 = end

  public:
    [[nodiscard]] pp_macro_t *Find(std::string_view name) { return FindImpl(name); }
    [[nodiscard]] const pp_macro_t *Find(std::string_view name) const { return FindImpl(name); }

    enum class eDefineResult { Added, Identical, Conflict };
    eDefineResult Define(pp_macro_t macro);
    void Undef(std::string_view name);

    uint32_t ChainPush(const uint32_t prev, const uint32_t macro_id);
    [[nodiscard]] bool ChainHas(const uint32_t node, const uint32_t macro_id) const;

    [[nodiscard]] std::vector<const pp_macro_t *> All() const;
    [[nodiscard]] uint32_t NextId() { return next_id_++; }

  private:
    uint32_t next_id_ = 1;

    pp_macro_t *FindImpl(std::string_view name) const;
    static bool IsIdentical(const pp_macro_t &lhs, const pp_macro_t &rhs);
};
} // namespace glslx
