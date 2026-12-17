# Lua 5.4.7 (vendored)

Source: https://www.lua.org/ftp/lua-5.4.7.tar.gz — `src/*.c`, `src/*.h`, minus the
standalone interpreter and compiler (`lua.c`, `luac.c`, `onelua.c`), which are not
part of a library build. `README.upstream.md` is upstream's own.

License: MIT (see `../lua/LICENSE` upstream text in `README`); Lua is distributed
under the same MIT license as this engine.

Built as a static `lua` target with no `LUA_USE_*` defines: the engine's sandbox
does not open `os`, `io` or `package`, so the POSIX/dlopen extras those defines
add are not needed and the build stays identical on every platform.

`scripting.md` describes the embedding; `UHE/src/UHE/Scripting/ScriptEngine.cpp`
is the only place that talks to the C API (through sol2).

One change to upstream's configuration, made from outside `src/`: the lua target
is compiled with `LUA_USER_H` naming `uhe_lua_user.h`, which fixes the string
hash seed (`luai_makeseed`) at 0. Upstream seeds it from the clock and the
address space layout, so `pairs()` visited string keys in a different order in
every process, and a script that drew `math.random` inside such a loop gave
another result with the same scene seed. The seed is upstream's defence against
hash flooding by untrusted input; scripts here are sandboxed project assets
that run under an instruction budget, so that is not the threat to design for.
