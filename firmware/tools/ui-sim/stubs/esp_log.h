#pragma once
#include <stdio.h>
#define ESP_LOGI(t, ...) do { if (0) { (void)t; printf(__VA_ARGS__); } } while (0)
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE(t, ...) do { printf("E %s: ", t); printf(__VA_ARGS__); printf("\n"); } while (0)
