-- Alternate records of the same shape at a single field access site.
local passes = tonumber(arg[1]) or 1000
local mode = arg[2] or "fields"
local rows = {}
for i = 1, 1024 do
    rows[i] = { "item", id = i, x = i + 1, y = i + 2, value = i + 3 }
end
local total = 0
local started = os.clock()
if mode == "fields" then
    for pass = 1, passes do
        for i = 1, 1024 do
            total = total + rows[i].value
        end
    end
elseif mode == "tags" then
    for pass = 1, passes do
        for i = 1, 1024 do
            if rows[i][1] == "item" then total = total + 1 end
        end
    end
elseif mode == "array" then
    for pass = 1, passes do
        for i = 1, 1024 do
            if rows[i] then total = total + 1 end
        end
    end
else
    error("unknown mode")
end
local elapsed = os.clock() - started
assert(total == passes * 1024 * (mode == "fields" and 515.5 or 1))
print(mode, total, elapsed)
