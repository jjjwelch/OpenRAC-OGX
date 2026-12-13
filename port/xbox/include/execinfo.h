/* <execinfo.h> for the original Xbox build: the port's crash and diagnostics code asks for the
 * call stack here. The Xbox has no unwinder or symbol table at run time, so these report no frames
 * (port/xbox/runtime/execinfo_xbox.c); a crash report then carries the game's own state and the
 * last function entered, which the runtime records anyway. */
#ifndef OPENRAC_XBOX_EXECINFO_H
#define OPENRAC_XBOX_EXECINFO_H

#ifdef __cplusplus
extern "C" {
#endif

int backtrace(void** frames, int size);
char** backtrace_symbols(void* const* frames, int size);
void backtrace_symbols_fd(void* const* frames, int size, int fd);

#ifdef __cplusplus
}
#endif

#endif
