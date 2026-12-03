#include "DebugLog.hpp"

#include "TerminalUi.hpp"
#include "esp_system.h"
#include "esp_timer.h"

#include <cstdio>
#include <new>

DebugLog& DebugLog::instance() noexcept {
    static DebugLog instance;
    return instance;
}
void DebugLog::install() noexcept {
    if (installed_) {
        return;
    }
    previous_ = &vprintf;
    previous_ = esp_log_set_vprintf(output);
    installed_ = true;
}
std::uint32_t DebugLog::seconds() noexcept {
    return static_cast<std::uint32_t>(esp_timer_get_time() / 1'000'000);
}
bool DebugLog::setEnabled(const bool enabled) noexcept {
    if (busy_.test_and_set(std::memory_order_acquire)) {
        return false;
    }
    const auto now = seconds();
    if (enabled) {
        if (!buffer_) {
            buffer_.reset(new (std::nothrow) DebugBuffer{});
            if (!buffer_) {
                busy_.clear(std::memory_order_release);
                return false;
            }
        }
        if (!buffer_->active(now)) {
            adapter_dropped_.store(0);
        }
        buffer_->setEnabled(true, now);
    } else {
        capture_enabled_.store(false, std::memory_order_release);
        buffer_.reset();
    }
    capture_enabled_.store(enabled, std::memory_order_release);
    busy_.clear(std::memory_order_release);
    return true;
}
bool DebugLog::status(Status& value) noexcept {
    if (busy_.test_and_set(std::memory_order_acquire)) {
        return false;
    }
    value.active = buffer_ && buffer_->active(seconds());
    value.dropped =
        (buffer_ ? buffer_->dropped() : 0U) + adapter_dropped_.load(std::memory_order_relaxed);
    capture_enabled_.store(value.active, std::memory_order_release);
    if (!value.active) {
        buffer_.reset();
    }
    busy_.clear(std::memory_order_release);
    return true;
}
bool DebugLog::pop(DebugBuffer::Message& value) noexcept {
    if (busy_.test_and_set(std::memory_order_acquire)) {
        return false;
    }
    const bool available = buffer_ && buffer_->pop(value, seconds());
    busy_.clear(std::memory_order_release);
    return available;
}
#if !defined(ESP_PLATFORM) || LED_CONTROLLER_WEB_DIAGNOSTICS_ENABLED
bool DebugLog::nextWebEntry(const std::uint32_t after, WebLogBuffer::Entry& output,
                            bool& gap) noexcept {
    if (busy_.test_and_set(std::memory_order_acquire))
        return false;
    const bool available = web_buffer_.nextAfter(after, output, gap);
    busy_.clear(std::memory_order_release);
    return available;
}
#endif
void DebugLog::setUartEnabled(const bool enabled) noexcept {
    uart_enabled_.store(enabled, std::memory_order_release);
}
bool DebugLog::uartEnabled() const noexcept {
    return uart_enabled_.load(std::memory_order_acquire);
}
void DebugLog::setUartColors(const bool enabled) noexcept {
    uart_colors_.store(enabled, std::memory_order_release);
}
void DebugLog::noteTransportDrop() noexcept {
    adapter_dropped_.fetch_add(1, std::memory_order_relaxed);
}
void DebugLog::excludePublisherTask(TaskHandle_t task) noexcept {
    publisher_.store(task);
}
int DebugLog::output(const char* format, va_list args) {
    auto& logger = instance();
    const bool uart_enabled = logger.uartEnabled();
    int result = 0;
    if (uart_enabled) {
        va_list uart_args;
        va_copy(uart_args, args);
        const char* const color =
            (!xPortInIsrContext() && logger.uart_colors_.load(std::memory_order_acquire))
                ? terminal_ui::logColor(format)
                : nullptr;
        if (color != nullptr) {
#if defined(ESP_PLATFORM)
            flockfile(stdout);
#endif
            std::fputs(color, stdout);
        }
        result = logger.previous_.load(std::memory_order_acquire)(format, uart_args);
        if (color != nullptr) {
            std::fputs(terminal_ui::kReset, stdout);
#if defined(ESP_PLATFORM)
            funlockfile(stdout);
#endif
        }
        va_end(uart_args);
    }
    // ESP_LOG is not an ISR API. Do not add formatting/queue work to such a call.
    const bool capture_requested =
#if !defined(ESP_PLATFORM) || LED_CONTROLLER_WEB_DIAGNOSTICS_ENABLED
        true;
#else
        logger.capture_enabled_.load(std::memory_order_acquire);
#endif
    if (!xPortInIsrContext() && capture_requested) {
        va_list copy;
        va_copy(copy, args);
        const int captured = logger.capture(format, copy);
        va_end(copy);
        if (!uart_enabled)
            result = captured;
    }
    return result;
}
int DebugLog::capture(const char* format, va_list args) noexcept {
    DebugBuffer::Message text{};
    const int written = std::vsnprintf(text.data(), text.size(), format, args);
    if (written <= 0) {
        return written;
    }
    // ASCII transport: remove control/ANSI bytes, preserve line breaks. Never emit broken UTF-8.
    std::size_t end = 0;
    bool escape = false;
    for (std::size_t i = 0; i + 1U < text.size() && text[i] != '\0'; ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        if (c == 27U) {
            escape = true;
            continue;
        }
        if (escape) {
            if (c >= 64U && c <= 126U && c != '[') {
                escape = false;
            }
            continue;
        }
        if (c == '\n' || c == '\t' || c >= 32U) {
            text[end++] = c < 127U ? static_cast<char>(c) : '?';
        }
    }
    text[end] = '\0';
    if (busy_.test_and_set(std::memory_order_acquire)) {
        noteTransportDrop();
        return written;
    }
#if !defined(ESP_PLATFORM) || LED_CONTROLLER_WEB_DIAGNOSTICS_ENABLED
    web_buffer_.push(text.data());
#endif
    if (buffer_ && capture_enabled_.load(std::memory_order_acquire) &&
        xTaskGetCurrentTaskHandle() != publisher_.load(std::memory_order_relaxed)) {
        if (static_cast<std::size_t>(written) >= text.size()) {
            buffer_->noteDropped();
        }
        static_cast<void>(buffer_->push(text.data(), seconds()));
    }
    busy_.clear(std::memory_order_release);
    return written;
}
const char* DebugLog::resetReason() noexcept {
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
        return "power_on";
    case ESP_RST_EXT:
        return "external";
    case ESP_RST_SW:
        return "software";
    case ESP_RST_PANIC:
        return "panic";
    case ESP_RST_INT_WDT:
        return "interrupt_watchdog";
    case ESP_RST_TASK_WDT:
        return "task_watchdog";
    case ESP_RST_WDT:
        return "watchdog";
    case ESP_RST_DEEPSLEEP:
        return "deep_sleep";
    case ESP_RST_BROWNOUT:
        return "brownout";
    case ESP_RST_SDIO:
        return "sdio";
    default:
        return "other";
    }
}
