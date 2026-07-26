local loader, load_error = package.loadlib(arg[1], "luaopen_luaxfixture")
assert(loader, load_error)
local fixture = loader()
package.cpath = arg[1]
local required_fixture = require("luaxfixture")
assert(required_fixture.buffer("searcher") == "buffer:searcher")
assert(package.loaded.luaxfixture == required_fixture)

local add_ten = fixture.make_adder(10)
assert(add_ten(5) == 15)

local value = {value = 4}
assert(fixture.table(value).value == 5)

local userdata = fixture.userdata(8)
assert(fixture.userdata_value(userdata) == 16)

local ok, message = pcall(fixture.failure, "expected")
assert(not ok and message:find("fixture failure: expected", 1, true))

assert(fixture.reference("registry-ok") == "registry-ok")
assert(fixture.buffer("ok") == "buffer:ok")
assert(fixture.nested(function(number) return number * 2 end) == 42)

local thread = coroutine.create(function()
	return fixture.yield_once()
end)
local first_ok, yielded = coroutine.resume(thread)
assert(first_ok and yielded == "yielded-from-c")
local second_ok, status, context, resumed = coroutine.resume(thread, "resume-value")
assert(second_ok)
assert(status == 1 and context == 77 and resumed == "resumed")
assert(coroutine.status(thread) == "dead")

print("Lua 5.4 C module compatibility ok")
