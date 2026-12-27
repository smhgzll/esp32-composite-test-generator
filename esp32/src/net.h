// WiFi, web page, WebSocket and HTTP endpoints.
#pragma once
#include <stddef.h>

void netBegin();
void netTick();                                        // from loop()
void netInfo(char *out, size_t n);                     // JSON members
void netSetWifi(const char *ssid, const char *pass);   // saved; needs a reboot
