-- v5.config is read-only, and says so; it still reads as a table.
local ok, why = pcall(function() v5.config.mode = "other" end)
local ok2, why2 = pcall(function() v5.config.other = 1 end)
local keys = {}
for key in pairs(v5.config) do keys[#keys + 1] = key end
table.sort(keys)
v5.log("set=" .. tostring(ok) .. " " .. tostring(ok2) .. " why=" .. tostring(why) .. "|" .. tostring(why2))
v5.log("keys=" .. table.concat(keys, ",") .. " mode=" .. tostring(v5.config.mode) .. " n=" .. tostring(#v5.config))
