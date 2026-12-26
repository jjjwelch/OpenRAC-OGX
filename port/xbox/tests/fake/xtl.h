/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2026 the OpenRAC contributors
 *
 * Just enough of the Xbox's <xtl.h> for storage_test.c to run storage.c on a PC. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <strings.h>
typedef uint32_t DWORD;
typedef unsigned short WCHAR;
typedef void *HANDLE;
typedef int BOOL;
typedef union { struct { uint32_t LowPart, HighPart; } u; uint64_t QuadPart; } ULARGE_INTEGER, LARGE_INTEGER;
typedef struct { DWORD dwFileAttributes, nFileSizeHigh, nFileSizeLow; } WIN32_FILE_ATTRIBUTE_DATA;
typedef struct { DWORD dwFileAttributes; char cFileName[260]; } WIN32_FIND_DATAA;
#define MAX_PATH 260
#define INVALID_HANDLE_VALUE ((HANDLE)(intptr_t)-1)
#define INVALID_FILE_ATTRIBUTES 0xFFFFFFFFu
#define FILE_ATTRIBUTE_DIRECTORY 0x10
#define FILE_ATTRIBUTE_NORMAL 0x80
#define GENERIC_READ 1
#define GENERIC_WRITE 2
#define FILE_SHARE_READ 1
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3
#define OPEN_ALWAYS 4
#define ERROR_SUCCESS 0
#define ERROR_FILE_NOT_FOUND 2
#define ERROR_NO_MORE_FILES 18
#define GetFileExInfoStandard 0
#define _snprintf snprintf
#define _strnicmp strncasecmp
#define _stricmp strcasecmp
BOOL GetFileAttributesExA(const char *, int, void *);
DWORD GetFileAttributesA(const char *);
HANDLE CreateFileA(const char *, DWORD, DWORD, void *, DWORD, DWORD, HANDLE);
DWORD GetFileSize(HANDLE, DWORD *);
BOOL ReadFile(HANDLE, void *, DWORD, DWORD *, void *);
BOOL WriteFile(HANDLE, const void *, DWORD, DWORD *, void *);
BOOL FlushFileBuffers(HANDLE);
BOOL CloseHandle(HANDLE);
BOOL DeleteFileA(const char *);
BOOL MoveFileA(const char *, const char *);
BOOL CreateDirectoryA(const char *, void *);
BOOL RemoveDirectoryA(const char *);
HANDLE FindFirstFileA(const char *, WIN32_FIND_DATAA *);
BOOL FindNextFileA(HANDLE, WIN32_FIND_DATAA *);
BOOL FindClose(HANDLE);
DWORD GetLastError(void);
BOOL GetDiskFreeSpaceExA(const char *, ULARGE_INTEGER *, ULARGE_INTEGER *, ULARGE_INTEGER *);
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
DWORD XCreateSaveGame(const char *, const WCHAR *, DWORD, DWORD, char *, unsigned);
DWORD XDeleteSaveGame(const char *, const WCHAR *);
