/*
 * Delay-load hook for Windows N-API addons running inside Electron/Node hosts
 * whose executable is not named node.exe (e.g. electron.exe or a branded app).
 */

#ifdef _MSC_VER

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <delayimp.h>
#include <string.h>

static HMODULE node_dll = NULL;
static HMODULE nw_dll = NULL;

static FARPROC WINAPI load_exe_hook(unsigned int event, DelayLoadInfo* info) {
  if (event == dliNotePreGetProcAddress) {
    FARPROC ret = NULL;
    ret = GetProcAddress(node_dll, info->dlp.szProcName);
    if (ret) {
      return ret;
    }
    ret = GetProcAddress(nw_dll, info->dlp.szProcName);
    return ret;
  }
  if (event == dliStartProcessing) {
    node_dll = GetModuleHandleA("node.dll");
    nw_dll = GetModuleHandleA("nw.dll");
    return NULL;
  }
  if (event != dliNotePreLoadLibrary) {
    return NULL;
  }
  if (_stricmp(info->szDll, "node.exe") != 0) {
    return NULL;
  }
  if (!node_dll) {
    node_dll = GetModuleHandleA(NULL);
  }
  return reinterpret_cast<FARPROC>(node_dll);
}

decltype(__pfnDliNotifyHook2) __pfnDliNotifyHook2 = load_exe_hook;

#endif
