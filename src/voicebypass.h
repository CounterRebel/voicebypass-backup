#pragma once
#include <windows.h>

void VbLog(const char* fmt, ...);
void VbInstallMicOverlay(void);
#define VB_LOG(fmt, ...) VbLog(fmt, ##__VA_ARGS__)
