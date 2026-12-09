-- The host hands the whole text on: the runner redacts, then cuts.
return v5.fail(string.rep("x", 900) .. "-end")
