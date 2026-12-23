#include "PPExpr.h"

#include <cctype>

namespace glslx {
namespace {
bool ParsePPNumber(const std::string_view text, uint32_t &out) {
    size_t i = 0;
    uint32_t base = 10;
    if (text.size() > 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        base = 16;
        i = 2;
    } else if (text.size() > 1 && text[0] == '0' && isdigit(static_cast<unsigned char>(text[1]))) {
        base = 8;
        i = 1;
    }

    if (i >= text.size()) {
        return false;
    }

    uint32_t value = 0;
    bool any = false;
    for (; i < text.size(); ++i) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        int digit = -1;
        if (isdigit(ch)) {
            digit = ch - '0';
        } else if (base == 16 && isxdigit(ch)) {
            digit = tolower(ch) - 'a' + 10;
        } else if (ch == 'u' || ch == 'U') {
            break;
        } else {
            return false; // float, invalid suffix, garbage
        }
        if (digit >= int(base)) {
            return false;
        }
        value = value * base + uint32_t(digit); // wrapping
        any = true;
    }
    if (!any) {
        return false;
    }
    out = value;
    return true;
}

// Precedence (GLSL ES): ternary < || < ^^ < && < | < ^ < & < equality < relational < shift < + - < * / %.
// 'eval' is false in dead short-circuited / ternary branches: syntax is parsed, semantics not reported.
class ExprParser {
    const std::vector<pp_token_t> &toks_;
    size_t pos_ = 0;
    std::string &error_;
    bool failed_ = false;

    void Fail(const char *msg) {
        if (!failed_) {
            error_ = msg;
            failed_ = true;
        }
    }

    [[nodiscard]] const pp_token_t *Peek() const { return pos_ < toks_.size() ? &toks_[pos_] : nullptr; }
    [[nodiscard]] bool NextIs(const char *punct) const {
        const pp_token_t *t = Peek();
        return t != nullptr && t->is_punct(punct);
    }
    bool Accept(const char *punct) {
        if (NextIs(punct)) {
            ++pos_;
            return true;
        }
        return false;
    }

    uint32_t ParseTernary(const bool eval);
    uint32_t ParseOr(const bool eval);
    uint32_t ParseXorOr(const bool eval);
    uint32_t ParseAnd(const bool eval);
    uint32_t ParseBitOr(const bool eval);
    uint32_t ParseBitXor(const bool eval);
    uint32_t ParseBitAnd(const bool eval);
    uint32_t ParseEquality(const bool eval);
    uint32_t ParseRelational(const bool eval);
    uint32_t ParseShift(const bool eval);
    uint32_t ParseAdditive(const bool eval);
    uint32_t ParseMultiplicative(const bool eval);
    uint32_t ParseUnary(const bool eval);
    uint32_t ParsePrimary(const bool eval);

  public:
    ExprParser(const std::vector<pp_token_t> &tokens, std::string &error) : toks_(tokens), error_(error) {}
    [[nodiscard]] uint32_t Parse() { return ParseTernary(true); }
    [[nodiscard]] bool Done() const { return pos_ >= toks_.size(); }
};

uint32_t ExprParser::ParseTernary(const bool eval) {
    const uint32_t cond = ParseOr(eval);
    if (!Accept("?")) {
        return cond;
    }
    const bool taken = !eval || cond != 0;
    const uint32_t then_val = ParseTernary(taken);
    if (!Accept(":")) {
        Fail("expected ':' in conditional expression");
        return 0;
    }
    const uint32_t else_val = ParseTernary(!taken);
    return eval ? (cond != 0 ? then_val : else_val) : 0u;
}

uint32_t ExprParser::ParseOr(const bool eval) {
    uint32_t v = ParseXorOr(eval);
    while (NextIs("||")) {
        ++pos_;
        const uint32_t r = ParseXorOr(!eval || v == 0);
        v = eval ? uint32_t(v != 0 || r != 0) : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseXorOr(const bool eval) {
    uint32_t v = ParseAnd(eval);
    while (NextIs("^^")) {
        ++pos_;
        const uint32_t r = ParseAnd(eval);
        v = eval ? uint32_t((v != 0) ^ (r != 0)) : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseAnd(const bool eval) {
    uint32_t v = ParseBitOr(eval);
    while (NextIs("&&")) {
        ++pos_;
        const uint32_t r = ParseBitOr(!eval || v != 0);
        v = eval ? uint32_t(v != 0 && r != 0) : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseBitOr(const bool eval) {
    uint32_t v = ParseBitXor(eval);
    while (NextIs("|")) {
        ++pos_;
        const uint32_t r = ParseBitXor(eval);
        v = eval ? v | r : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseBitXor(const bool eval) {
    uint32_t v = ParseBitAnd(eval);
    while (NextIs("^")) {
        ++pos_;
        const uint32_t r = ParseBitAnd(eval);
        v = eval ? v ^ r : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseBitAnd(const bool eval) {
    uint32_t v = ParseEquality(eval);
    while (NextIs("&")) {
        ++pos_;
        const uint32_t r = ParseEquality(eval);
        v = eval ? v & r : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseEquality(const bool eval) {
    uint32_t v = ParseRelational(eval);
    while (true) {
        const bool eq = NextIs("==");
        const bool ne = NextIs("!=") || NextIs("<>");
        if (!eq && !ne) {
            break;
        }
        ++pos_;
        const uint32_t r = ParseRelational(eval);
        v = eval ? (eq ? uint32_t(v == r) : uint32_t(v != r)) : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseRelational(const bool eval) {
    uint32_t v = ParseShift(eval);
    while (true) {
        int op = -1;
        if (NextIs("<")) {
            op = 0;
        } else if (NextIs(">")) {
            op = 1;
        } else if (NextIs("<=")) {
            op = 2;
        } else if (NextIs(">=")) {
            op = 3;
        }
        if (op < 0) {
            break;
        }
        ++pos_;
        const uint32_t r = ParseShift(eval);
        if (eval) {
            const int32_t l = int32_t(v);
            const int32_t rr = int32_t(r);
            v = op == 0 ? uint32_t(l < rr) : op == 1 ? uint32_t(l > rr) : op == 2 ? uint32_t(l <= rr) : uint32_t(l >= rr);
        } else {
            v = 0u;
        }
    }
    return v;
}

uint32_t ExprParser::ParseShift(const bool eval) {
    uint32_t v = ParseAdditive(eval);
    while (true) {
        const bool left = NextIs("<<");
        if (!left && !NextIs(">>")) {
            break;
        }
        ++pos_;
        const uint32_t r = ParseAdditive(eval);
        v = eval ? (left ? uint32_t(int32_t(v) << (r & 31u)) : uint32_t(int32_t(v) >> (r & 31u))) : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseAdditive(const bool eval) {
    uint32_t v = ParseMultiplicative(eval);
    while (true) {
        const bool add = NextIs("+");
        if (!add && !NextIs("-")) {
            break;
        }
        ++pos_;
        const uint32_t r = ParseMultiplicative(eval);
        v = eval ? (add ? v + r : v - r) : 0u;
    }
    return v;
}

uint32_t ExprParser::ParseMultiplicative(const bool eval) {
    uint32_t v = ParseUnary(eval);
    while (true) {
        int op = -1;
        if (NextIs("*")) {
            op = 0;
        } else if (NextIs("/")) {
            op = 1;
        } else if (NextIs("%")) {
            op = 2;
        }
        if (op < 0) {
            break;
        }
        ++pos_;
        const uint32_t r = ParseUnary(eval);
        if (!eval) {
            v = 0u;
            continue;
        }
        if (op == 0) {
            v = v * r;
        } else {
            if (r == 0) {
                Fail("division by zero in #if expression");
                v = 0u;
                continue;
            }
            v = op == 1 ? uint32_t(int32_t(v) / int32_t(r)) : uint32_t(int32_t(v) % int32_t(r));
        }
    }
    return v;
}

uint32_t ExprParser::ParseUnary(const bool eval) {
    if (Accept("!")) {
        const uint32_t v = ParseUnary(eval);
        return eval ? uint32_t(v == 0) : 0u;
    }
    if (Accept("~")) {
        const uint32_t v = ParseUnary(eval);
        return eval ? ~v : 0u;
    }
    if (Accept("+")) {
        return ParseUnary(eval);
    }
    if (Accept("-")) {
        const uint32_t v = ParseUnary(eval);
        return eval ? uint32_t(-int32_t(v)) : 0u;
    }
    return ParsePrimary(eval);
}

uint32_t ExprParser::ParsePrimary(const bool eval) {
    const pp_token_t *t = Peek();
    if (t == nullptr) {
        Fail("unexpected end of #if expression");
        return 0;
    }
    if (t->is(ePPTokType::Number)) {
        ++pos_;
        uint32_t v = 0;
        if (!ParsePPNumber(t->text, v)) {
            Fail("invalid integer constant in #if expression");
            return 0;
        }
        return v;
    }
    if (t->is(ePPTokType::Identifier)) {
        ++pos_;
        return 0u; // undefined identifiers evaluate to 0
    }
    if (Accept("(")) {
        const uint32_t v = ParseTernary(eval);
        if (!Accept(")")) {
            Fail("unbalanced parentheses in #if expression");
        }
        return v;
    }
    Fail("malformed #if expression");
    return 0;
}
} // namespace

bool EvaluatePPExpr(const std::vector<pp_token_t> &tokens, uint32_t &out, std::string &error) {
    ExprParser parser(tokens, error);
    out = parser.Parse();
    if (!error.empty()) {
        return false;
    }
    if (!parser.Done()) {
        error = "trailing tokens in #if expression";
        return false;
    }
    return true;
}
} // namespace glslx
