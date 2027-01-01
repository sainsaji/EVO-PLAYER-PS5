/*
 * Force-included before every vendored Lua file (-include in the Makefile).
 *
 * The app module can only call libc functions EVO already imports (a new one is
 * a null import: SIGSEGV at address 0 on first call). Lua's only call that EVO
 * does not need otherwise is localeconv(), for the decimal point. EVO never
 * sets a locale, so the point is always '.', and this keeps localeconv out.
 */
#ifndef EVO_LUA_USER_H
#define EVO_LUA_USER_H
#define lua_getlocaledecpoint() ('.')
#endif
