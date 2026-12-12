# Bind the worker and every generated control to the actual archives, including
# uncommitted runtime changes and the selected static Unicorn installation.
set(inputs "${CONFIG}")
foreach(path IN LISTS ARCHIVES)
    file(SHA256 "${path}" digest)
    string(APPEND inputs ":${digest}")
endforeach()
string(SHA256 id "${inputs}")
file(WRITE "${OUTPUT}" "extern const char live_build_id[] __attribute__((used)) = \"ps5-live-${id}\";\n")
