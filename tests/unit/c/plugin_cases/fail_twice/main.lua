-- The first end stands: what came after it is not said.
local ok = pcall(function() return v5.fail("first") end)
v5.log("caught=" .. tostring(ok))
return v5.plan{ ttl_s = 5 }
