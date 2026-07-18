local formatter = require("src.formatter")

local source = "int main(){const char* s=\"a;{}\"; char c='}'; for (int i=0; i<2; ++i) {x++;} // ;{}\n}"
local expected = "int main(){const char* s=\"a;{}\"; char c='}'; for (int i=0; i<2; ++i) {x++;} // ;{}\n}"

local formatted = formatter.format_cpp_code(source)
assert(formatted == expected, "unexpected formatter output:\n" .. formatted)
assert(formatter.format_cpp_code(source) == formatted, "formatter output is not deterministic")

print("formatter tests passed")
