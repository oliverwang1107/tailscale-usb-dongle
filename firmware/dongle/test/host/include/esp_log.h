/* Host test stand-in: arguments are evaluated (UBSan sees them), nothing is printed. */
#pragma once
static inline void host_log_sink(const char *tag, const char *fmt, ...) { (void)tag; (void)fmt; }
#define ESP_LOGE(tag, ...) host_log_sink(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) host_log_sink(tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) host_log_sink(tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) host_log_sink(tag, __VA_ARGS__)
