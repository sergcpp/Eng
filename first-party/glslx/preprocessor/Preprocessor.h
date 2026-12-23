#pragma once

#include <climits>
#include <functional>
#include <istream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// C99-style preprocessor over pp-tokens: PPLexer scans, PPMacro expands, PPExpr evaluates #if;
// this driver handles directives/includes and re-emits text preserving physical line counts.

namespace glslx {

std::unique_ptr<std::istream> default_include_callback(const char *path, bool is_system_path);

struct macro_def_t {
    std::string name;
    int value; // only numbers for now
};

struct preprocessor_config_t {
    bool strip_comments = false;
    int empty_macro_value = INT_MAX;
    std::vector<macro_def_t> default_macros;
    std::function<std::unique_ptr<std::istream>(const char *path, bool is_system_path)> include_callback =
        default_include_callback;
};

struct pp_macro_info_t {
    std::string name;
    bool is_function_like = false;
};

class Preprocessor {
    struct Impl;
    std::unique_ptr<Impl> impl_;

  public:
    explicit Preprocessor(std::unique_ptr<std::istream> stream, preprocessor_config_t config = {});
    explicit Preprocessor(std::string_view source, preprocessor_config_t config = {});
    ~Preprocessor();

    Preprocessor(const Preprocessor &) = delete;
    Preprocessor &operator=(const Preprocessor &) = delete;

    [[nodiscard]] std::string_view error() const;
    [[nodiscard]] std::vector<std::string_view> errors() const;
    [[nodiscard]] std::string Process();
    [[nodiscard]] std::vector<pp_macro_info_t> macros() const;
};
} // namespace glslx
