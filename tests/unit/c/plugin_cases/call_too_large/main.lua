local ok, why = pcall(v5.http.get, "http://192.0.2.1/" .. string.rep("a", 70000))
v5.log("ok=" .. tostring(ok) .. " why=" .. tostring(why))
