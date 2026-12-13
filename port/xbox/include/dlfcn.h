/* <dlfcn.h> for the original Xbox build. A title is one image with no loader to ask, so dladdr
 * answers that no library holds the address (port/xbox/runtime/execinfo_xbox.c); the crash report
 * then names no module, which is the truth on the Xbox. */
#ifndef OPENRAC_XBOX_DLFCN_H
#define OPENRAC_XBOX_DLFCN_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Dl_info {
    const char* dli_fname;
    void* dli_fbase;
    const char* dli_sname;
    void* dli_saddr;
} Dl_info;

int dladdr(const void* address, Dl_info* info);

#ifdef __cplusplus
}
#endif

#endif
