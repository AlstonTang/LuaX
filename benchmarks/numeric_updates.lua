-- Reuse one read/write site across instances and numeric representations.
local count = tonumber(arg[1]) or 1000000
local mode = arg[2] or "counter"
local records = {}
for i = 1, 128 do
    records[i] = { 1, x = 1, y = 2, count = 0 }
end
local counter = records[1]
local function step(a, b)
    return (a or 2) * 3 + (b or 1)
end

local total = 0
local start = os.clock()
if mode == "counter" then
    for i = 1, count do counter.count = counter.count + 1 end
    total = counter.count
elseif mode == "scatter" then
    for i = 1, count do
        local row = records[(i - 1) % 128 + 1]
        row.count = row.count + 1
    end
    for i = 1, 128 do total = total + records[i].count end
elseif mode == "nested" then
    for pass = 1, count do
        for i = 1, 128 do total = total + records[i][1] end
    end
elseif mode == "defaults" then
    for i = 1, count do total = total + step(i) + step(1, i) end
else
    error("unknown mode")
end
local elapsed = os.clock() - start
if mode == "defaults" then
    assert(total == 2 * count * (count + 1) + 4 * count)
elseif mode == "nested" then
    assert(total == count * 128)
else
    assert(total == count)
end
print(mode, total, elapsed)
