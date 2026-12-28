local formatter = require("src.formatter")

local source = "int main(){const char* s=\"a;{}\"; char c='}'; for (int i=0; i<2; ++i) {x++;} // ;{}\n}"
local expected = "int main(){const char* s=\"a;{}\"; char c='}'; for (int i=0; i<2; ++i) {x++;} // ;{}\n}"

local formatted = formatter.format_cpp_code(source)
assert(formatted == expected, "unexpected formatter output:\n" .. formatted)
assert(formatter.format_cpp_code(source) == formatted, "formatter output is not deterministic")

local quoted = "auto s = \"a\\\"}/*\"; char c = '\\''; // }"
local nested = "{\n{\n" .. quoted .. "\n/* }\n{ */ x = a / b;\n} }\n  done();\n"
local indented = "{\n\t{\n\t\t" .. quoted .. "\n\t\t/* }\n\t\t{ */ x = a / b;\n} }\ndone();\n"
assert(formatter.format_cpp_code(nested) == indented, "escaped quotes, comments and leading braces")
assert(formatter.format_cpp_code("{\nx(); }\ny();") == "{\n\tx(); }\ny();", "trailing close brace")

print("formatter tests passed")
