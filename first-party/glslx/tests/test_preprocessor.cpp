#include "test_common.h"

#include <algorithm>
#include <cstring>
#include <sstream>

#include "../preprocessor/Preprocessor.h"

void test_preprocessor() {
    using namespace glslx;

    printf("Test preprocessor       | ");

    auto HasMacro = [](const Preprocessor &preprocessor, std::string_view macro) -> bool {
        for (const auto &entry : preprocessor.macros()) {
            if (entry.name == macro) {
                return true;
            }
        }
        return false;
    };
    auto CountNl = [](const std::string &s) { return size_t(std::count(s.begin(), s.end(), '\n')); };

    { // no macros
        static const char source[] = "#version 450\n"
                                     "#extension GL_GOOGLE_include_directive : require\n"
                                     "void main/* this is a comment*/(/*void*/) {\n"
                                     "    return/*   */ 42;\n"
                                     "}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // no macros (2)
        static const char source[] = "1.0001 1.00001f vec4(1.0f, 0.2, 0.223, 1.0001f);";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // no macros (3)
        static const char source[] = "float c = nebula(layer2_coord * 3.0) * 0.35 - 0.05";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // no macros (4): strings pass through untouched
        static const char source[] = "void main() {\n\tprintf(\"test \\n\");\n}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // no macros (5)
        static const char source[] = "Line above\n\n// \"\\p\"\nLine below\nfloat getNumber() {\n\treturn 1.0;\n}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // no macros (6)
        static const char source[] = "A;// Commentary";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // object-like macro
        static const char source[] = "#define VALUE 42\n"
                                     "#define VALUE 42\n"
                                     "void main() {\n"
                                     "    return VALUE;\n"
                                     "}";
        static const char expected[] = "\n\nvoid main() {\n"
                                       "    return 42;\n"
                                       "}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // object-like macro (2)
        static const char source[] = "#   define Foo";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(preprocessor.macros().size() == 1);
        require(HasMacro(preprocessor, "Foo"));
    }
    { // redefining a macro with a different body is an error
        static const char source[] = "#define VALUE 42\n"
                                     "#define VALUE 43\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
    }
    { // default-initialized macro
        static const char source[] = "#define VALUE\n"
                                     "VALUE";
        static const char expected[] = "\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // empty_macro_value config
        static const char source[] = "#define VALUE\n"
                                     "VALUE";
        preprocessor_config_t config;
        config.empty_macro_value = 1;
        Preprocessor preprocessor(source, config);
        require(preprocessor.Process() == "\n1");
        require(preprocessor.error().empty());
    }
    { // default macros config
        static const char source[] = "#if NAME == 7\nPASSED\n#endif\n";
        preprocessor_config_t config;
        config.default_macros.push_back({"NAME", 7});
        Preprocessor preprocessor(source, config);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(CountNl(output) == 3);
        require(output.find("PASSED") != std::string::npos);
    }
    { // line directive builtin
        static const char source[] = "__LINE__\n"
                                     "__LINE__\n"
                                     "__LINE__";
        static const char expected[] = "1\n2\n3";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // function-like macro
        static const char source[] = "#define ADD(X, Y) X + Y\n"
                                     "#define ADD(X, Y) X + Y\n"
                                     "void main() {\n"
                                     "    return ADD(2, 3);\n"
                                     "}";
        static const char expected[] = "\n\nvoid main() {\n"
                                       "    return 2 + 3;\n"
                                       "}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // function-like macro (2)
        static const char source[] = "#define FOO(X, Y) Foo.getValue(X, Y)\n"
                                     "FOO(42, input.value)";
        static const char expected[] = "\nFoo.getValue(42, input.value)";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // function-like macro (3): line splices keep the character before the backslash
        static const char source[] = "#define FOO(X) \\\n"
                                     "int X; \\\n"
                                     "int X ## _Additional;\nFOO(Test)";
        static const char expected[] = "\n\n\nint Test; int Test_Additional;";
        Preprocessor preprocessor(source);
        const std::string output = preprocessor.Process();
        require(output == expected);
        require(preprocessor.error().empty());
    }
    { // function-like macro (4)
        static const char source[] = "#define FOO(X, Y) X(Y)\n"
                                     "FOO(Foo, Test(0, 0))";
        static const char expected[] = "\nFoo(Test(0, 0))";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // function-like macro (5)
        static const char source[] = "#define FOO(X)\n"
                                     "FOO(42)";
        static const char expected[] = "\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // function-like macro (6)
        static const char source[] = "#define unpack_unorm_16(x) (float(x) / 65535.0)\n"
                                     "unpack_unorm_16((42) + 1)";
        static const char expected[] = "\n(float((42) + 1) / 65535.0)";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // function-like macro (7): invocation may span lines, lines are preserved
        static const char source[] = "#define ADD(X, Y) X + Y\n"
                                     "void main() {\n"
                                     "    return ADD(2,\n"
                                     "               3);\n"
                                     "}";
        static const char expected[] = "\nvoid main() {\n"
                                       "    return 2 + 3;\n\n"
                                       "}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // function-like macro (8)
        static const char source[] = "#define ADD(X, Y) X + Y\n"
                                     "void main() {\n"
                                     "    return ADD(ADD(2, 1), 3);\n"
                                     "}";
        static const char expected[] = "\nvoid main() {\n"
                                       "    return 2 + 1 + 3;\n"
                                       "}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // empty macro arguments map positionally
        static const char source[] = "#define F(X, Y) [X][Y]\n"
                                     "F(, b)\n"
                                     "F(a,)\n"
                                     "F(,)";
        static const char expected[] = "\n[][b]\n[a][]\n[][]";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // arity errors
        static const char source[] = "#define F(X, Y) X\nF(1)";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
    }
    { // stringize
        static const char source[] = "#define FOO(Name) #Name\n"
                                     " FOO(Text)";
        static const char expected[] = "\n \"Text\"";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // stringize escapes
        static const char source[] = "#define S(x) #x\n"
                                     "S(a \"b\" \\c)";
        static const char expected[] = "\n\"a \\\"b\\\" \\\\c\"";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // '##' outside a macro is left alone
        static const char source[] = "AAA   ## BB";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // '##' pastes tokens and re-classifies the merged spelling
        static const char source[] = "#define CAT(a, b) a ## b\n"
                                     "CAT(vec, 4) CAT(x, y) CAT(1, 2.0f)\n"
                                     "#define MAKE_ID(name, uid) name ## _ ## uid\n"
                                     "MAKE_ID(binding, 7)";
        Preprocessor preprocessor(source);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(output.find("vec4 xy 12.0f") != std::string::npos);
        require(output.find("binding_7") != std::string::npos);
    }
    { // string literals are not macro-expanded
        static const char source[] = "#define FOO 1\n\"FOO is here\"";
        static const char expected[] = "\n\"FOO is here\"";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // self-referential object macro terminates
        static const char source[] = "#define A A\nA";
        static const char expected[] = "\nA";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // self-referential function macro terminates
        static const char source[] = "#define f(x) f(x)\nf(1)";
        static const char expected[] = "\nf(1)";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // mutually recursive macros terminate
        static const char source[] = "#define a b\n#define b a\na";
        static const char expected[] = "\n\na";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // directives at end of file without trailing newline terminate
        static const char source[] = "#if 1";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty()); // unbalanced conditional
    }
    { // #define at end of file without trailing newline
        static const char source[] = "#define A B";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(preprocessor.error().empty());
    }
    { // unterminated macro invocation at EOF is an error
        static const char source[] = "#define F(x) x\nF(";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
    }
    { // stray #else / #endif are errors, not crashes
        {
            Preprocessor p1("#else\nfoo");
            require(p1.Process().empty());
            require(!p1.error().empty());
        }
        {
            Preprocessor p2("#endif\nfoo");
            require(p2.Process().empty());
            require(!p2.error().empty());
        }
    }
    { // unknown directive is an error
        static const char source[] = "#iffy\nfoo\n#endif\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
    }
    { // '#' only starts a directive at the beginning of a line
        static const char source[] = "#if 0\na #endif b\n#endif\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == "\n\n\n");
        require(preprocessor.error().empty());
    }
    { // null directive preserves its line
        static const char source[] = "#version 450\n"
                                     "#\n"
                                     "void main() {}";
        static const char expected[] = "#version 450\n"
                                       "\n"
                                       "void main() {}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // line splices in plain code keep characters and lines
        static const char source[] = "int x = 1 +\\\n2;\n";
        static const char expected[] = "int x = 1 +2;\n\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // include directive
        static const char input[] = "#include <system>\n"
                                    "two";
        static const char system_input[] = "one\n";
        static const char expected[] = "\none\n"
                                       "two";
        preprocessor_config_t config;
        config.include_callback = [](const char *path, const bool is_system_path) {
            require(is_system_path);
            require(strcmp(path, "system") == 0);
            return std::make_unique<std::istringstream>(system_input);
        };
        Preprocessor preprocessor(input, config);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // include path may contain spaces
        static const char input[] = "#include \"a b.glsl\"";
        preprocessor_config_t config;
        config.include_callback = [](const char *path, const bool) {
            require(strcmp(path, "a b.glsl") == 0);
            return std::make_unique<std::istringstream>("ok");
        };
        Preprocessor preprocessor(input, config);
        require(preprocessor.Process() == "ok");
        require(preprocessor.error().empty());
    }
    { // a macro defined in an include must stay valid after the include stream ends
        static const char input[] = "#include \"defs.glsl\"\n"
                                    "#if GUARD_MACRO\non\n#else\noff\n#endif\n";
        preprocessor_config_t config;
        config.include_callback = [](const char *path, const bool) {
            return std::make_unique<std::istringstream>("#define GUARD_MACRO 1\n");
        };
        Preprocessor preprocessor(input, config);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(output.find("on") != std::string::npos);
        require(output.find("off") == std::string::npos);
    }
    { // include path from a macro
        static const char input[] = "#define H \"inc.glsl\"\n#include H\n";
        preprocessor_config_t config;
        config.include_callback = [](const char *path, const bool) {
            require(strcmp(path, "inc.glsl") == 0);
            return std::make_unique<std::istringstream>("included\n");
        };
        Preprocessor preprocessor(input, config);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(output.find("included") != std::string::npos);
    }
    { // system/non-system include directives
        static const char source[] = "#include <system>\n"
                                     "#include \"non_system_path\"\n"
                                     "void main() {\n"
                                     "    return ADD(2, 3);\n"
                                     "}";
        static const char expected[] = "\n\nvoid main() {\n"
                                       "    return ADD(2, 3);\n"
                                       "}";
        int include_count = 0;
        preprocessor_config_t config;
        config.include_callback = [&include_count](const char *path, const bool is_system_path) {
            if (include_count == 0) {
                require(is_system_path);
                require(strcmp(path, "system") == 0);
            } else if (include_count == 1) {
                require(!is_system_path);
                require(strcmp(path, "non_system_path") == 0);
            }
            ++include_count;
            return std::make_unique<std::istringstream>();
        };
        Preprocessor preprocessor(source, config);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
        require(include_count == 2);
    }
    { // include directive without newline
        static const char source[] = "#include <iostream>";
        preprocessor_config_t config;
        config.include_callback = [](const char *path, const bool is_system_path) {
            require(is_system_path);
            require(strcmp(path, "iostream") == 0);
            return std::make_unique<std::istringstream>();
        };
        Preprocessor preprocessor(source, config);
        require(preprocessor.Process().empty());
        require(preprocessor.error().empty());
    }
    { // include with trailing junk is an error
        static const char source[] = "#include <system> junk\n";
        preprocessor_config_t config;
        config.include_callback = [](const char *, const bool) {
            return std::make_unique<std::istringstream>("");
        };
        Preprocessor preprocessor(source, config);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
    }
    { // include guards: line counts are preserved across all included files, idempotent
        static const char source_main[] = "#define FOO\n"
                                          "#include \"source1.h\"\n"
                                          "#include \"source2.h\"\n";
        static const char source1[] = "#ifndef SOURCE1_H\n"
                                      "#define SOURCE1_H\n"
                                      "#include <system>\n"
                                      "#endif\n";
        static const char source2[] = "#ifndef SOURCE2_H\n"
                                      "#define SOURCE2_H\n"
                                      "#include \"source3.h\"\n"
                                      "#endif\n";
        static const char source3[] = "#ifndef SOURCE3_H\n"
                                      "#define SOURCE3_H\n"
                                      "#include <system>\n"
                                      "#endif\n";
        static const char system_source[] = "#ifndef SYSTEM_H\n"
                                            "#define SYSTEM_H\n"
                                            "#define DEFINE1\n"
                                            "#ifdef DEFINE1\n"
                                            "int x = 42;\n"
                                            "#elif defined(UNDEFINED)\n"
                                            "int x = 14;\n"
                                            "#else\n"
                                            "int x = 16;\n"
                                            "#endif\n"
                                            "#endif\n";
        preprocessor_config_t config;
        config.include_callback = [](const char *path, const bool is_system_path) {
            if (strcmp(path, "source1.h") == 0) {
                require(!is_system_path);
                return std::make_unique<std::istringstream>(source1);
            }
            if (strcmp(path, "source2.h") == 0) {
                require(!is_system_path);
                return std::make_unique<std::istringstream>(source2);
            }
            if (strcmp(path, "source3.h") == 0) {
                require(!is_system_path);
                return std::make_unique<std::istringstream>(source3);
            }
            require(is_system_path);
            require(strcmp(path, "system") == 0);
            return std::make_unique<std::istringstream>(system_source);
        };
        Preprocessor preprocessor(source_main, config);
        const std::string output = preprocessor.Process();
        require(!output.empty());
        require(preprocessor.error().empty());
        require(CountNl(output) == CountNl(source_main) + CountNl(source1) + CountNl(source2) +
                                     CountNl(source3) + 2 * CountNl(system_source));
        require(output.find("int x = 42;") != std::string::npos);
        require(output.find("int x = 14;") == std::string::npos);
        require(output.find("int x = 16;") == std::string::npos);

        Preprocessor second(output);
        const std::string output2 = second.Process();
        require(second.error().empty());
        require(output == output2);
    }
    { // cyclic includes are cut off by the depth limit
        preprocessor_config_t config;
        config.include_callback = [](const char *, const bool) {
            return std::make_unique<std::istringstream>("#include <again>\n");
        };
        Preprocessor preprocessor("#include <again>\n", config);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
    }
    { // failed include is an error
        preprocessor_config_t config;
        config.include_callback = [](const char *, const bool) { return nullptr; };
        Preprocessor preprocessor("#include <nope>\n", config);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
    }
    { // simple #if #endif
        static const char source[] = "#if FOO\none\n#endif\n two three";
        static const char expected[] = "\n\n\n two three";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // simple #if #else #endif
        static const char source[] = "#if FOO\n"
                                     " // this block will be skipped\n"
                                     " if block\n"
                                     "#else\n"
                                     " else block\n"
                                     "#endif";
        static const char expected[] = "\n\n\n\n else block\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // simple #if #else #endif (2)
        static const char source[] = "#if 1\n"
                                     " if block\n"
                                     "#else\n"
                                     " else block\n"
                                     "#endif";
        static const char expected[] = "\n if block\n\n\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // simple #if #elif #else #endif
        static const char source[] = "#if 0\n"
                                     "one\n"
                                     "#elif 1\n"
                                     "two\n"
                                     "#else\n"
                                     "three\n"
                                     "#endif";
        static const char expected[] = "\n\n\ntwo\n\n\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // more complex #elif case
        static const char source[] = "#if 0\n"
                                     "    one\n"
                                     "#elif 0\n"
                                     "    two\n"
                                     "#elif 1\n"
                                     "    three\n"
                                     "#else\n"
                                     "    four\n"
                                     "#endif";
        static const char expected[] = "\n\n\n\n\n    three\n\n\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // #elif after #else is an error
        static const char source[] = "#if 0\n"
                                     "    one\n"
                                     "#else\n"
                                     "    four\n"
                                     "#elif 1\n"
                                     "    three\n"
                                     "#endif";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
    }
    { // nested conditions
        static const char source[] = "#if 1\n"
                                     "    one\n"
                                     "#if 0\n"
                                     "    two\n"
                                     "#endif\n"
                                     "    four\n"
                                     "#elif 0\n"
                                     "    three\n"
                                     "#endif";
        static const char expected[] = "\n    one\n\n\n\n    four\n\n\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // #ifdef block
        static const char source[] = "#ifdef FOO\n"
                                     "    one\n"
                                     "#endif\n"
                                     "    two";
        static const char expected[] = "\n\n\n"
                                       "    two";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // #ifndef + #undef
        static const char source[] = "#define FOO\n"
                                     "#undef FOO\n"
                                     "#ifndef FOO\n"
                                     "    one\n"
                                     "#endif\n"
                                     "#undef FOO";
        static const char expected[] = "\n\n\n    one\n\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // skipped branches define nothing but keep their lines
        static const char source[] = "#if 0\n"
                                     "#define NOPE 1\n"
                                     "#endif\n"
                                     "NOPE";
        Preprocessor preprocessor(source);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(CountNl(output) == 3);
        require(output.find("NOPE") != std::string::npos);
        require(!HasMacro(preprocessor, "NOPE"));
    }
    { // expressions
        static const char source[] = "#define A 1\n"
                                     "#define C 0\n"
                                     "#if A && B\n#define PASSED_0\n#else\n#define FAILED_0\n#endif\n"
                                     "#if A || B\n#define PASSED_1\n#else\n#define FAILED_1\n#endif\n"
                                     "#if !A\n#define PASSED_2\n#else\n#define FAILED_2\n#endif\n"
                                     "#if A + B\n#define PASSED_3\n#else\n#define FAILED_3\n#endif\n"
                                     "#if A - B\n#define PASSED_4\n#else\n#define FAILED_4\n#endif\n"
                                     "#if A * 2\n#define PASSED_5\n#else\n#define FAILED_5\n#endif\n"
                                     "#if A / 1\n#define PASSED_6\n#else\n#define FAILED_6\n#endif\n"
                                     "#if C\n#define PASSED_7\n#else\n#define FAILED_7\n#endif\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty() == false);
        require(preprocessor.error().empty());
        require(!HasMacro(preprocessor, "PASSED_0"));
        require(HasMacro(preprocessor, "FAILED_0"));
        require(HasMacro(preprocessor, "PASSED_1"));
        require(!HasMacro(preprocessor, "FAILED_1"));
        require(!HasMacro(preprocessor, "PASSED_2"));
        require(HasMacro(preprocessor, "FAILED_2"));
        require(HasMacro(preprocessor, "PASSED_3"));
        require(!HasMacro(preprocessor, "FAILED_3"));
        require(HasMacro(preprocessor, "PASSED_4"));
        require(!HasMacro(preprocessor, "FAILED_4"));
        require(HasMacro(preprocessor, "PASSED_5"));
        require(!HasMacro(preprocessor, "FAILED_5"));
        require(HasMacro(preprocessor, "PASSED_6"));
        require(!HasMacro(preprocessor, "FAILED_6"));
        require(!HasMacro(preprocessor, "PASSED_7"));
        require(HasMacro(preprocessor, "FAILED_7"));
    }
    { // function macros in expressions
        static const char source[] = "#define A 1\n"
                                     "#define AND(X, Y) (X && Y)\n"
                                     "#if AND(A, 0)\n#define PASSED\n#else\n#define FAILED\n#endif\n"
                                     "#if AND(A, 1)\n#define PASSED_1\n#else\n#define FAILED_1\n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(!HasMacro(preprocessor, "PASSED"));
        require(HasMacro(preprocessor, "FAILED"));
        require(HasMacro(preprocessor, "PASSED_1"));
        require(!HasMacro(preprocessor, "FAILED_1"));
    }
    { // expression after a function-like macro call is not dropped
        static const char source[] = "#define AND(X, Y) ((X) && (Y))\n"
                                     "#if AND(1, 1) && 0\n#define PASSED\n#else\n#define FAILED\n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(!HasMacro(preprocessor, "PASSED"));
        require(HasMacro(preprocessor, "FAILED"));
    }
    { // defined() forms
        static const char source[] = "#define A 1\n"
                                     "#define C 0\n"
                                     "#if defined(B) || defined(A)\n#define PASSED_0\n#else\n#define FAILED_0\n#endif\n"
                                     "#if defined(C) && defined(A)\n#define PASSED_1\n#else\n#define FAILED_1\n#endif\n"
                                     "#if defined FOO\n#define FAILED_2\n#else\n#define PASSED_2\n#endif\n"
                                     "#if defined A\n#define PASSED_3\n#else\n#define FAILED_3\n#endif\n"
                                     "#if defined ( A )\n#define PASSED_4\n#else\n#define FAILED_4\n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(HasMacro(preprocessor, "PASSED_0"));
        require(HasMacro(preprocessor, "PASSED_1"));
        require(HasMacro(preprocessor, "PASSED_2"));
        require(HasMacro(preprocessor, "PASSED_3"));
        require(HasMacro(preprocessor, "PASSED_4"));
    }
    { // defined() without operand is an error
        Preprocessor p1("#if defined\n#endif");
        require(p1.Process().empty());
        require(!p1.error().empty());
    }
    { // parenthesized subexpressions evaluate fully
        static const char source[] = "#if (1 + 2) == 4\n#define PASSED\n#else\n#define FAILED\n#endif\n"
                                     "#if (1 + 2) == 3\n#define PASSED_1\n#else\n#define FAILED_1\n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(!HasMacro(preprocessor, "PASSED"));
        require(HasMacro(preprocessor, "FAILED"));
        require(HasMacro(preprocessor, "PASSED_1"));
    }
    { // number formats
        static const char source[] = "#if 0xFF == 255\n#define P0\n#endif\n"
                                     "#if 010 == 8\n#define P1\n#endif\n"
                                     "#if 0x10u == 16\n#define P2\n#endif\n"
                                     "#if (1 << 4) == 16\n#define P3\n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(HasMacro(preprocessor, "P0"));
        require(HasMacro(preprocessor, "P1"));
        require(HasMacro(preprocessor, "P2"));
        require(HasMacro(preprocessor, "P3"));
    }
    { // operators: unary minus, bitwise, modulo, ternary, logical xor
        static const char source[] = "#if -1 < 0\n#define P0\n#endif\n"
                                     "#if (5 & 3) == 1\n#define P1\n#endif\n"
                                     "#if (5 | 2) == 7\n#define P2\n#endif\n"
                                     "#if (5 ^ 3) == 6\n#define P3\n#endif\n"
                                     "#if (7 % 3) == 1\n#define P4\n#endif\n"
                                     "#if ~0 == -1\n#define P5\n#endif\n"
                                     "#if 0 ? 1 : 2\n#define P6\n#endif\n"
                                     "#if 1 ^^ 1\n#define FAILED_7\n#else\n#define P7\n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(HasMacro(preprocessor, "P0"));
        require(HasMacro(preprocessor, "P1"));
        require(HasMacro(preprocessor, "P2"));
        require(HasMacro(preprocessor, "P3"));
        require(HasMacro(preprocessor, "P4"));
        require(HasMacro(preprocessor, "P5"));
        require(HasMacro(preprocessor, "P6"));
        require(HasMacro(preprocessor, "P7"));
    }
    { // short-circuiting avoids division by zero, dead ternary branch too
        static const char source[] = "#if 0 && (1 / 0)\n#define FAILED_0\n#else\n#define PASSED_0\n#endif\n"
                                     "#if 1 || (1 / 0)\n#define PASSED_1\n#else\n#define FAILED_1\n#endif\n"
                                     "#if 0 ? 1 / 0 : 1\n#define PASSED_2\n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(HasMacro(preprocessor, "PASSED_0"));
        require(!HasMacro(preprocessor, "FAILED_0"));
    }
    { // division by zero in an evaluated position is an error
        Preprocessor p1("#if 1 / 0\n#endif");
        require(p1.Process().empty());
        require(!p1.error().empty());
    }
    { // malformed expressions are errors
        {
            Preprocessor p1("#if 1 +\nx\n#endif");
            require(p1.Process().empty());
            require(!p1.error().empty());
        }
        {
            Preprocessor p2("#if 1 )\nx\n#endif");
            require(p2.Process().empty());
            require(!p2.error().empty());
        }
        {
            Preprocessor p3("#if\nx\n#endif");
            require(p3.Process().empty());
            require(!p3.error().empty());
        }
    }
    { // expressions in skipped groups are not evaluated, but still counted
        static const char source[] = "#if 0\n#if 1/0\n#endif\n#endif\nint x;";
        Preprocessor preprocessor(source);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(CountNl(output) == 4);
        require(output.find("int x;") != std::string::npos);
    }
    { // /* this * / sequence */ and comment-like text stays intact
        static const char source[] = "/*int foo() {\n\treturn 0 ;//* 42; // nested looking\n}\n*/\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // strip comments
        static const char source[] = "int main(int argc, char** argv) {\n\t// TEST COMMENT\n\treturn -1;\n}\n";
        static const char expected[] = "int main(int argc, char** argv) {\n\t\n\treturn -1;\n}\n";
        preprocessor_config_t config;
        config.strip_comments = true;
        Preprocessor preprocessor(source, config);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // strip comments keeps lines of multi-line comments
        static const char source[] = "a\n/*\ntwo\nlines\n*/\nb\n";
        preprocessor_config_t config;
        config.strip_comments = true;
        Preprocessor preprocessor(source, config);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(CountNl(output) == CountNl(source));
        require(output.find("two") == std::string::npos);
    }
    { // unterminated block comment is an error
        Preprocessor p1("int a;\n/* never closed\n");
        require(p1.Process().empty());
        require(!p1.error().empty());
    }
    { // unterminated string literal is an error
        Preprocessor p1("int a;\n\"nope\n");
        require(p1.Process().empty());
        require(!p1.error().empty());
    }
    { // extension macros
        static const char source[] = "#version 450\n"
                                     "#extension GL_KHR_shader_subgroup_basic : enable\n"
                                     "#if defined(GL_KHR_shader_subgroup_basic)\n"
                                     "#define NUM 42\n"
                                     "#else\n"
                                     "#define NUM 24\n"
                                     "#endif\n"
                                     "int func() {\n"
                                     "    return NUM;\n"
                                     "}";
        static const char expected[] = "#version 450\n"
                                       "#extension GL_KHR_shader_subgroup_basic : enable\n"
                                       "\n\n\n\n\n"
                                       "int func() {\n"
                                       "    return 42;\n"
                                       "}";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == expected);
        require(preprocessor.error().empty());
    }
    { // #extension re-enable does not clash with itself
        static const char source[] = "#extension GL_A : enable\n"
                                     "#extension GL_A : enable\n"
                                     "#if defined(GL_A)\n P \n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(HasMacro(preprocessor, "GL_A"));
    }
    { // passthrough directives
        static const char source[] = "#version 123\n"
                                     "#line 42 \"file.glsl\"\n"
                                     "#warning 1111\n"
                                     "#warning 2222\n"
                                     "#error 33333\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == source);
        require(preprocessor.error().empty());
    }
    { // #line affects __LINE__ and diagnostic file
        static const char source[] = "#line 10 \"foo.glsl\"\n"
                                     "__LINE__\n";
        Preprocessor preprocessor(source);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(output == "#line 10 \"foo.glsl\"\n10\n");
    }
    { // #line shifts subsequent diagnostics
        static const char source[] = "#line 100\n"
                                     "#else\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(!preprocessor.error().empty());
        require(preprocessor.error().find(":100:") != std::string::npos);
    }
    { // string_view constructor does not read past the view
        static std::string big = "int x = 42;GARBAGE AFTER END OF VIEW";
        std::string_view view(big.data(), 11);
        Preprocessor preprocessor(view);
        require(preprocessor.Process() == "int x = 42;");
        require(preprocessor.error().empty());
    }
    { // line count invariant on a mixed source
        static const char source[] = "#define A(x) \\\n"
                                     "    x \\\n"
                                     "    + 1\n"
                                     "#ifdef A\n"
                                     "#endif\n"
                                     "vec4 v = A(2);\n";
        Preprocessor preprocessor(source);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(CountNl(output) == CountNl(source));
        require(output.find("2 + 1") != std::string::npos);
    }
    { // CRLF sources normalize to LF but keep their line count
        static const char source[] = "int x = 1;\r\nint y = 2;\r\n";
        Preprocessor preprocessor(source);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(CountNl(output) == 2);
        require(output.find('\r') == std::string::npos);
    }
    { // macro invocation with whitespace before '(' still calls
        static const char source[] = "#define F(x) [x]\nF (7)";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == "\n[7]");
        require(preprocessor.error().empty());
    }
    { // object-like definition with parenthesized body
        static const char source[] = "#define FOO (x)\nFOO";
        Preprocessor preprocessor(source);
        require(preprocessor.Process() == "\n(x)");
        require(preprocessor.error().empty());
    }
    { // __LINE__ cannot be redefined
        Preprocessor p1("#define __LINE__ 1\n");
        require(p1.Process().empty());
        require(!p1.error().empty());
    }
    { // #define body referencing another macro re-scans the expansion
        static const char source[] = "#define ONE 1\n"
                                     "#define VALUE ONE\n"
                                     "#if VALUE == 1\n#define P\n#endif\n";
        Preprocessor preprocessor(source);
        require(!preprocessor.Process().empty());
        require(preprocessor.error().empty());
        require(HasMacro(preprocessor, "P"));
    }
    { // macro named like its own parameter is substituted correctly
        static const char source[] = "#define F(x) x + x\n"
                                     "#define x 100\n"
                                     "F(2)";
        Preprocessor preprocessor(source);
        const std::string output = preprocessor.Process();
        require(preprocessor.error().empty());
        require(output.find("2 + 2") != std::string::npos);
        require(output.find("100") == std::string::npos);
    }
    { // directive errors report multiple diagnostics and keep if/endif blocks balanced
        static const char source[] = "#elif 1\n"
                                     "body\n"
                                     "#endif\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(preprocessor.errors().size() == 2);
        require(preprocessor.errors()[0].find("unexpected #elif") != std::string::npos);
        require(preprocessor.errors()[1].find("unexpected #endif") != std::string::npos);
        require(preprocessor.error() == preprocessor.errors()[0]);
    }
    { // conditional with a broken expression still balances the block
        static const char source[] = "#if (\n"
                                     "int a;\n"
                                     "#else\n"
                                     "int b;\n"
                                     "#endif\n";
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(preprocessor.errors().size() == 1);
        require(preprocessor.errors()[0].find(":1:") != std::string::npos);
    }
    { // the error count is capped
        std::string source;
        for (int i = 0; i < 40; ++i) {
            source += "#elif 1\n";
        }
        Preprocessor preprocessor(source);
        require(preprocessor.Process().empty());
        require(preprocessor.errors().size() == 32);
    }

    printf("OK\n");
}
