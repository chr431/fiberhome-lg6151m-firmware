-- load takes text alone, with a reader, a name and an environment.
local f, why = load("\027Lua junk")
v5.log("bytecode=" .. tostring(f) .. " | " .. tostring(why))
local g = load("return 1 + 1")
v5.log("text=" .. (g and g() or "nil"))
local h = load("return x", "=chunk", "t", { x = 7 })
v5.log("env=" .. (h and h() or "nil"))
local parts = { "return 2", " * 3" }
local i = 0
local r = load(function() i = i + 1 return parts[i] end)
v5.log("reader=" .. (r and r() or "nil"))
local bad, why2 = load("return 1", "=x", "b")
v5.log("mode=" .. type(bad) .. " " .. tostring(why2))
