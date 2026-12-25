/* The few XAPI calls OpenRAC's own C and C++ make on the original Xbox, declared here so that
 * those files need not include <xtl.h> (which pulls in the whole Win32-style SDK and conflicts with
 * libc++'s view of the C library). Names and stdcall decorations are those of RXDK's libxapi.lib.
 * Files of port/xbox/platform that need more of the SDK include <xtl.h> themselves.
 */
#ifndef OPENRAC_XBOX_SYS_H
#define OPENRAC_XBOX_SYS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OPENRAC_XAPI __attribute__((stdcall))

/* VirtualAlloc / VirtualFree (allocation type and protection values as in winnt.h). */
#define XBOX_MEM_COMMIT 0x1000u
#define XBOX_MEM_RESERVE 0x2000u
#define XBOX_MEM_DECOMMIT 0x4000u
#define XBOX_MEM_RELEASE 0x8000u
#define XBOX_MEM_TOP_DOWN 0x100000u
#define XBOX_PAGE_READWRITE 0x04u
#define XBOX_PAGE_EXECUTE_READWRITE 0x40u
void* OPENRAC_XAPI VirtualAlloc(void* address, unsigned long size, unsigned long type,
                                unsigned long protect);
int OPENRAC_XAPI VirtualFree(void* address, unsigned long size, unsigned long type);

/* Files: read in whole blocks (the C library's stdio reads a character at a time on the Xbox). */
#define XBOX_GENERIC_READ 0x80000000u
#define XBOX_FILE_SHARE_READ 0x1u
#define XBOX_OPEN_EXISTING 3u
#define XBOX_FILE_ATTRIBUTE_NORMAL 0x80u
#define XBOX_FILE_BEGIN 0u
#define XBOX_INVALID_HANDLE ((void*)(intptr_t)-1)
void* OPENRAC_XAPI CreateFileA(const char* name, unsigned long access, unsigned long share, void* security,
                               unsigned long disposition, unsigned long flags, void* template_file);
int OPENRAC_XAPI ReadFile(void* file, void* buffer, unsigned long bytes, unsigned long* read, void* overlapped);
unsigned long OPENRAC_XAPI SetFilePointer(void* file, long distance, long* distance_high, unsigned long method);
int OPENRAC_XAPI CloseHandle(void* handle);

/* CreateFileA and the rest write the thread's last error into its thread-local block, which a
 * thread made by std::thread (RXDK's thrd_create asks the kernel for none) does not have: its first
 * CreateFileA wrote to address 1Ch and stopped the console. Called before a file is used on a thread
 * that may be such a one; gives it a block, shared, as only the last error is kept there. */
void* OPENRAC_XAPI KeGetCurrentThread(void);
static inline void openrac_xbox_thread_block(void) {
    static uint32_t block[64];
    void** const tls = (void**)((char*)KeGetCurrentThread() + 0x28); /* KTHREAD.TlsData */
    if (*tls == 0) {
        *tls = block;
    }
}

/* The debug channel (xbdm / a debugger), and time. */
void OPENRAC_XAPI OutputDebugStringA(const char* text);
unsigned long OPENRAC_XAPI GetTickCount(void);
int OPENRAC_XAPI QueryPerformanceCounter(int64_t* count);
int OPENRAC_XAPI QueryPerformanceFrequency(int64_t* frequency);
void OPENRAC_XAPI Sleep(unsigned long milliseconds);

/* Memory and video facts. */
typedef struct xbox_memory_status {
    unsigned long length;
    unsigned long memory_load;
    unsigned long total_phys;
    unsigned long avail_phys;
    unsigned long total_page_file;
    unsigned long avail_page_file;
    unsigned long total_virtual;
    unsigned long avail_virtual;
} xbox_memory_status;
void OPENRAC_XAPI GlobalMemoryStatus(xbox_memory_status* status);
unsigned long OPENRAC_XAPI XGetVideoStandard(void);
unsigned long OPENRAC_XAPI XGetVideoFlags(void);
#define XBOX_VIDEO_STANDARD_PAL_I 3u
#define XBOX_VIDEO_FLAGS_PAL_60HZ 0x40u

/* Physically contiguous memory (kernel exports). The result is the memory's kernel address. */
void* OPENRAC_XAPI MmAllocateContiguousMemoryEx(unsigned long size, unsigned long lowest_physical,
                                               unsigned long highest_physical, unsigned long alignment,
                                               unsigned long protect);
unsigned long OPENRAC_XAPI MmGetPhysicalAddress(void* address);

/* Returns to the dashboard (both arguments null). */
unsigned long OPENRAC_XAPI XLaunchNewImageA(const char* image, void* launch_data);
#define XLaunchNewImage XLaunchNewImageA

#ifdef __cplusplus
}
#endif

#endif
