v5.log(v5.hash.md5("abc"))
v5.log(v5.hash.sha1("abc"))
v5.log(v5.hash.sha256("abc"))
local text = "The quick brown fox jumps over the lazy dog"
v5.log(v5.hash.hmac_md5("key", text))
v5.log(v5.hash.hmac_sha1("key", text))
v5.log(v5.hash.hmac_sha256("key", text))
local ok, why = pcall(v5.hash.md5, string.rep("a", 1048577))
v5.log("big=" .. tostring(ok) .. " " .. tostring(why))
