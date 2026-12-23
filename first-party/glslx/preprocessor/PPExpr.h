#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "PPLexer.h"

namespace glslx {

// Evaluates an already-expanded, trivia-free integer constant expression (the GLSL ES #if
// subset): undefined identifiers are 0; division by zero and malformed syntax are errors.
bool EvaluatePPExpr(const std::vector<pp_token_t> &tokens, uint32_t &out, std::string &error);
} // namespace glslx
