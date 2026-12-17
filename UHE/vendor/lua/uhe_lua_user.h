/*
** Engine configuration for the lua target only, included by lua.h through
** LUA_USER_H (see CMakeLists.txt and README.vendor.md).
*/
#ifndef UHE_LUA_USER_H
#define UHE_LUA_USER_H

/* A fixed string hash seed, so pairs() visits string keys in the same order in every process. */
#define luai_makeseed(L) ((unsigned int)0)

#endif
