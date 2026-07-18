local function same(actual, expected, label)
    assert(actual == expected, label .. ": expected " .. tostring(expected) .. ", got " .. tostring(actual))
end

-- These cases are also valid under Lua 5.4, so this file is a differential
-- fixture: it must pass both there and after native transpilation.
same(("auto x = value;\n"):match("^auto x = (.-);\n$"), "value", "anchored minimal capture")
same(("<first><second>"):match("^<(.-)><(.-)>$"), "first", "first minimal capture")
same(select(2, ("<first><second>"):match("^<(.-)><(.-)>$")), "second", "second minimal capture")
same(("abc123"):match("^(%a+)(%d+)$"), "abc", "anchored class capture")
same(select(2, ("abc123"):match("^(%a+)(%d+)$")), "123", "second class capture")
same(("abcabc"):match("^(%a+)%1$"), "abc", "backreference")
same(("abc"):match("()b"), 2, "position capture")

local first, last, capture = ("xx<value>yy"):find("<(.-)>")
same(first, 3, "find start")
same(last, 9, "find end")
same(capture, "value", "find capture")
same((";\nX"):find(";\n.", 1, true), nil, "plain find does not treat dot as wildcard")
same((";\n."):find(";\n.", 1, true), 1, "plain find exact match")
same(("skip value"):match("(%a+)", 6), "value", "match init position")

local replaced, count = ("a1 b22"):gsub("(%a)(%d+)", "%1=%2")
same(replaced, "a=1 b=22", "gsub captures")
same(count, 2, "gsub count")
local limited = ("aaaa"):gsub("a", "b", 2)
same(limited, "bbaa", "gsub replacement limit")

print("pattern tests passed")
