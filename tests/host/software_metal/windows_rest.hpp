// what Direct3D 11's device uses of Windows and the host's headers leave out: include it in front of every source
// (-include). no test has a window, a shared handle or a GDI surface: device.hpp's functions for them end the test
#pragma once
#ifdef __cplusplus // the C sources get it too, and need nothing of it
#include "util_win32_compat.h"

typedef long long LONG64;
typedef void *HGDIOBJ, *HBITMAP;
struct BITMAPINFOHEADER {
  DWORD biSize;
  LONG biWidth, biHeight;
  WORD biPlanes, biBitCount;
  DWORD biCompression, biSizeImage;
  LONG biXPelsPerMeter, biYPelsPerMeter;
  DWORD biClrUsed, biClrImportant;
};
struct BITMAPINFO {
  BITMAPINFOHEADER bmiHeader;
  DWORD bmiColors[1];
};
constexpr UINT BI_RGB = 0, DIB_RGB_COLORS = 0;
HDC CreateCompatibleDC(HDC);
HBITMAP CreateDIBSection(HDC, const BITMAPINFO *, UINT, void **, HANDLE, DWORD);
HGDIOBJ SelectObject(HDC, HGDIOBJ);
BOOL DeleteObject(HGDIOBJ);
BOOL DeleteDC(HDC);
BOOL GdiFlush();
BOOL IntersectRect(RECT *, const RECT *, const RECT *);

constexpr DWORD FILE_MAP_ALL_ACCESS = 0xf001f, FILE_MAP_WRITE = 2, FILE_MAP_READ = 4, PAGE_READWRITE = 4,
                ERROR_ALREADY_EXISTS = 183;
constexpr DWORD GENERIC_ALL = 0x10000000, GENERIC_WRITE = 0x40000000;
HANDLE CreateFileMappingA(HANDLE, SECURITY_ATTRIBUTES *, DWORD, DWORD, DWORD, const char *);
HANDLE CreateFileMappingW(HANDLE, SECURITY_ATTRIBUTES *, DWORD, DWORD, DWORD, const WCHAR *);
HANDLE OpenFileMappingA(DWORD, BOOL, const char *);
HANDLE OpenFileMappingW(DWORD, BOOL, const WCHAR *);
void *MapViewOfFile(HANDLE, DWORD, DWORD, DWORD, SIZE_T);
BOOL UnmapViewOfFile(const void *);
DWORD GetLastError();

constexpr int THREAD_PRIORITY_BELOW_NORMAL = -1;
BOOL SetEvent(HANDLE);
DWORD GetCurrentThreadId();
BOOL QueryPerformanceCounter(LARGE_INTEGER *);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *);
unsigned long long GetTickCount64();
void OutputDebugStringA(const char *);
void DebugBreak();
namespace mullion {
HRESULT openHandleByName(const WCHAR *, DWORD, HANDLE *); // mullion_fence.hpp's, which only Windows has
}

// Direct3D's
constexpr HRESULT D3D11_ERROR_TOO_MANY_UNIQUE_STATE_OBJECTS = 0x887c0001,
                  D3D11_ERROR_DEFERRED_CONTEXT_MAP_WITHOUT_INITIAL_DISCARD = 0x887c0004;
constexpr HRESULT E_UNEXPECTED = 0x8000ffff, E_ACCESSDENIED = 0x80070005;
#define D3D_FEATURE_LEVEL_12_2 D3D_FEATURE_LEVEL(0xc200)
constexpr unsigned D3D11_IA_VERTEX_INPUT_STRUCTURE_ELEMENT_COUNT = 32, D3D11_CLIP_OR_CULL_DISTANCE_COUNT = 8;
#define D3D11_DECODE_FILTER_REDUCTION D3D12_DECODE_FILTER_REDUCTION
#define D3D11_FILTER_REDUCTION_TYPE_COMPARISON D3D12_FILTER_REDUCTION_TYPE_COMPARISON
#define D3D11_FILTER_REDUCTION_TYPE_MINIMUM D3D12_FILTER_REDUCTION_TYPE_MINIMUM
#define D3D11_FILTER_REDUCTION_TYPE_MAXIMUM D3D12_FILTER_REDUCTION_TYPE_MAXIMUM
#endif
