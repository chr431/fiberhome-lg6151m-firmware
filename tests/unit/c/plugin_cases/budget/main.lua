-- A limit the runner names ends the run, and pcall does not catch it.
local ok, why = pcall(v5.http.get, "http://192.0.2.1/probe")
v5.log("caught=" .. tostring(ok))
return v5.plan{ ttl_s = 5 }
