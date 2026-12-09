local a = v5.http.get("http://192.0.2.1/probe")
v5.log("get=" .. a.status .. "," .. a.body .. "," .. tostring(a.truncated) .. "," .. a.url .. "," ..
       a.headers["content-type"])
local b = v5.http.post("http://192.0.2.1/login", "user=a&pass=b",
    { ["Content-Type"] = "application/x-www-form-urlencoded" })
v5.log("post=" .. b.status)
local c = v5.http.request{ method = "HEAD", url = "http://192.0.2.1/x", headers = { Accept = "*/*" } }
v5.log("head=" .. c.status)
local d = v5.http.request{ url = "http://192.0.2.1/y", body = "" }
v5.log("default=" .. d.status)
