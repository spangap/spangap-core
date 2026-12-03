/* mbedTLS input-record buffer pool (CONFIG_SPANGAP_TLS_BUF_POOL).
 *
 * Every TLS or DTLS session holds one input buffer of MBEDTLS_SSL_IN_CONTENT_LEN
 * plus record overhead for its whole life: one contiguous ~17 KB block. On a
 * heap without PSRAM that block stops existing minutes after boot, long before
 * the memory it needs runs out. The pool takes those blocks while the heap is
 * still whole and serves exactly that request size from them; every other
 * mbedTLS allocation goes to mbedTLS's own allocator unchanged. */
#include "mem.h"

#include <string.h>
#include "sdkconfig.h"

#if CONFIG_SPANGAP_TLS_BUF_POOL > 0

#include "freertos/FreeRTOS.h"
/* C declarations without a C++ guard; first, because mbedTLS's own headers
 * include it too. */
extern "C" {
#include "esp_mem.h"
}
#include "mbedtls/platform.h"

/* MBEDTLS_SSL_IN_BUFFER_LEN (record header, IV, MAC, CBC padding and content)
 * is private to mbedTLS; 512 bytes covers its overhead with any configuration
 * this platform builds. A request in [content, slot] is the input buffer. */
#define POOL_SLOTS  CONFIG_SPANGAP_TLS_BUF_POOL
#define SLOT_MIN    ((size_t)CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN)
#define SLOT_SIZE   (SLOT_MIN + 512)

static uint8_t*     s_pool;
static uint32_t     s_used;            /* bit i: slot i lent out */
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

static void* poolCalloc(size_t n, size_t size) {
    size_t bytes;
    if (__builtin_mul_overflow(n, size, &bytes)) return nullptr;
    if (bytes >= SLOT_MIN && bytes <= SLOT_SIZE) {
        int slot = -1;
        portENTER_CRITICAL(&s_mux);
        for (int i = 0; i < POOL_SLOTS; i++) {
            if (!(s_used & (1u << i))) { s_used |= 1u << i; slot = i; break; }
        }
        portEXIT_CRITICAL(&s_mux);
        if (slot >= 0) {
            uint8_t* p = s_pool + (size_t)slot * SLOT_SIZE;
            memset(p, 0, bytes);
            return p;
        }
    }
    return esp_mbedtls_mem_calloc(n, size);
}

static void poolFree(void* p) {
    uint8_t* b = (uint8_t*)p;
    if (b >= s_pool && b < s_pool + (size_t)POOL_SLOTS * SLOT_SIZE) {
        int slot = (int)((size_t)(b - s_pool) / SLOT_SIZE);
        portENTER_CRITICAL(&s_mux);
        s_used &= ~(1u << slot);
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    esp_mbedtls_mem_free(p);
}

/* A constructor runs once the heap exists and before any task does, which is
 * the one moment every slot is sure to find its contiguous block. */
__attribute__((constructor)) static void tlsBufPoolReserve() {
    s_pool = (uint8_t*)heap_caps_malloc((size_t)POOL_SLOTS * SLOT_SIZE,
                                        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (s_pool) mbedtls_platform_set_calloc_free(poolCalloc, poolFree);
}

extern "C" int tlsBufPoolFree(void) {
    if (!s_pool) return -1;
    portENTER_CRITICAL(&s_mux);
    uint32_t used = s_used;
    portEXIT_CRITICAL(&s_mux);
    return POOL_SLOTS - __builtin_popcount(used);
}

#else

extern "C" int tlsBufPoolFree(void) { return -1; }

#endif
