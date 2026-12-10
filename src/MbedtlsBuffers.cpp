#include <esp_heap_caps.h>
#include <Arduino.h>

extern "C" {
    void *__real_mbedtls_calloc(size_t n, size_t size);
    void __real_mbedtls_free(void *ptr);

    void *__wrap_mbedtls_calloc(size_t n, size_t size) {
        if (psramFound()) {
            void *ptr = heap_caps_calloc(n, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (ptr != nullptr) {
                return ptr;
            }
        }
        return __real_mbedtls_calloc(n, size);
    }

    void __wrap_mbedtls_free(void *ptr) {
        if (ptr == nullptr) return;
        // heap_caps_free() safely frees memory from both PSRAM and internal DRAM
        heap_caps_free(ptr);
    }
}
