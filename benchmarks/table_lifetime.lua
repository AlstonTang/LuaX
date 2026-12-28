-- Keep the tables live together to measure memory density and reclamation.
-- Arguments are table count and mode (pairs, grow, cycle).
local n = tonumber(arg[1]) or 120000
local kind = arg[2] or "pairs"
local t = {}
local start = os.clock()
if kind == "pairs" then
    for i = 1, n do t[i] = {i, i + 1} end
elseif kind == "grow" then
    for i = 1, n do
        local a = {}
        a[1] = i
        a[2] = i + 1
        t[i] = a
    end
elseif kind == "cycle" then
    for i = 1, n do
        local a = {i, i + 1}
        a.self = a
        t[i] = a
    end
else
    error("unknown table mode")
end
local built = os.clock() - start
local check = t[n][2]
assert(check == n + 1 and #t == n)
t = nil
local released = os.clock() - start
collectgarbage("collect")
local collected = os.clock() - start
print(kind, check, built, released, collected)
