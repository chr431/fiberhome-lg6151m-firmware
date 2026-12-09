-- A refusal is an error pcall catches.
local ok, why = pcall(v5.http.get, "http://192.0.2.1/probe")
v5.log("ok=" .. tostring(ok) .. " why=" .. tostring(why))
