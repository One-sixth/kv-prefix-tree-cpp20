// Minimal Win32 API declarations for syntax-checking src/os/win32.cpp on Linux.
// Not a functional implementation; only used with -DPVS_WINDOWS_SYNTAX_CHECK.
#pragma once
#include <cstddef>
#include <cstdint>

#ifndef NOMINMAX
#define NOMINMAX 1
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN 1
#endif
#define GENERIC_READ 0x80000000UL
#define GENERIC_WRITE 0x40000000UL
#define FILE_SHARE_READ 0x00000001UL
#define FILE_SHARE_WRITE 0x00000002UL
#define FILE_SHARE_DELETE 0x00000004UL
#define OPEN_ALWAYS 4
#define OPEN_EXISTING 3
#define FILE_ATTRIBUTE_NORMAL 0x00000080UL
#define FILE_FLAG_OPEN_REPARSE_POINT 0x00200000UL
#define LOCKFILE_EXCLUSIVE_LOCK 0x00000002UL
#define LOCKFILE_FAIL_IMMEDIATELY 0x00000001UL
#define MOVEFILE_REPLACE_EXISTING 0x00000001UL
#define MOVEFILE_WRITE_THROUGH 0x00000008UL
#define ERROR_LOCK_VIOLATION 33UL
#define FILE_BEGIN 0
#define CP_UTF8 65001
enum FileInfoByHandleClass { FileIdInfo = 38 };

using DWORD = unsigned long;
using BOOL = int;
using LPCWSTR = const wchar_t*;
using LPCSTR = const char*;
using LPWSTR = wchar_t*;
using UINT = unsigned int;
using ULONG = unsigned long;
using HANDLE = void*;
#define INVALID_HANDLE_VALUE (reinterpret_cast<HANDLE>(static_cast<std::uintptr_t>(-1)))
using LPDWORD = DWORD*;

struct OVERLAPPED {
    std::uintptr_t Internal;
    std::uintptr_t InternalHigh;
    DWORD Offset;
    DWORD OffsetHigh;
    HANDLE hEvent;
};
struct FILE_ID_128 { unsigned char Identifier[16]; };
struct FILE_ID_INFO {
    unsigned long long VolumeSerialNumber;
    FILE_ID_128 FileId;
};
struct LARGE_INTEGER { long long QuadPart; };

extern "C" {
DWORD GetLastError();
BOOL CloseHandle(HANDLE);
HANDLE CreateFileW(LPCWSTR, DWORD, DWORD, void*, DWORD, DWORD, HANDLE);
BOOL LockFileEx(HANDLE, DWORD, DWORD, DWORD, DWORD, OVERLAPPED*);
BOOL UnlockFileEx(HANDLE, DWORD, DWORD, DWORD, OVERLAPPED*);
BOOL WriteFile(HANDLE, const void*, DWORD, LPDWORD, OVERLAPPED*);
BOOL ReadFile(HANDLE, void*, DWORD, LPDWORD, OVERLAPPED*);
BOOL FlushFileBuffers(HANDLE);
BOOL SetFilePointerEx(HANDLE, LARGE_INTEGER, LARGE_INTEGER*, DWORD);
BOOL SetEndOfFile(HANDLE);
BOOL MoveFileExW(LPCWSTR, LPCWSTR, DWORD);
DWORD GetCurrentProcessId();
int MultiByteToWideChar(UINT, DWORD, LPCSTR, int, LPWSTR, int);
int WideCharToMultiByte(UINT, DWORD, LPCWSTR, int, char*, int, LPCSTR, BOOL*);
BOOL GetFileInformationByHandleEx(HANDLE, int, void*, DWORD);
DWORD GetEnvironmentVariableW(LPCWSTR, LPWSTR, DWORD);
}
