local first = v5.include("a.lua")
local second = v5.include("a.lua")
v5.log("runs=" .. tostring(runs) .. " same=" .. tostring(first == second) .. " value=" .. first.name)
