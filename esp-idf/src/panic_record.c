/* Panic record kept across the reset that follows a panic.
 *
 * The panic handler prints its report on the console, and the console is not
 * always there to receive it: a USB console with no host attached (or one that
 * has just been detached on purpose) drops every byte. esp_panic_handler() is
 * wrapped (-Wl,--wrap in CMakeLists.txt) so the reason, the faulting PC, the
 * return address and the code-looking words at the top of the faulting stack
 * land in RTC memory that survives the software reset; panicRecordReport()
 * logs them once on the next boot. Decode the addresses against the ELF of the
 * image that was running (addr2line -pfiaC -e <elf> <addr>...). */

#include <stdint.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_memory_utils.h"
#include "esp_private/panic_internal.h"
#include "esp_private/cache_utils.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if __XTENSA__
#include "xtensa_context.h"
#else
#include "riscv/rvruntime-frames.h"
#endif

#define PANIC_RECORD_MAGIC  0x50414e43u   /* "PANC" */
#define PANIC_RECORD_WORDS  32            /* code-looking stack words kept */
#define PANIC_RECORD_SCAN   2048          /* stack words scanned for them */

typedef struct {
  uint32_t magic;
  uint32_t pc, ra, sp;
  uint32_t nStack;
  uint32_t stack[PANIC_RECORD_WORDS];
  char     reason[48];
  char     task[16];   /* task running when it panicked */
} panic_record_t;

static RTC_NOINIT_ATTR panic_record_t s_rec;

void __real_esp_panic_handler(panic_info_t* info);

/* Runs inside the panic handler: cache may be off and nothing may block, so
 * only IRAM code, register reads and reads of internal RAM. A reason string in
 * flash is copied only while the cache is up. */
void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t* info) {
  /* A nested panic (fault inside the first report) keeps the first record. */
  if (s_rec.magic != PANIC_RECORD_MAGIC) {
    s_rec.pc = (uint32_t)info->addr;
    s_rec.ra = s_rec.sp = 0;
    s_rec.nStack = 0;
    s_rec.reason[0] = 0;
    const void* f = info->frame;
    if (f && esp_ptr_internal(f)) {
#if __XTENSA__
      const XtExcFrame* x = (const XtExcFrame*)f;
      s_rec.ra = x->a0;
      s_rec.sp = x->a1;
#else
      const RvExcFrame* r = (const RvExcFrame*)f;
      s_rec.ra = r->ra;
      s_rec.sp = r->sp;
#endif
    }
    const uint32_t* sp = (const uint32_t*)s_rec.sp;
    for (int i = 0; i < PANIC_RECORD_SCAN && s_rec.nStack < PANIC_RECORD_WORDS; i++) {
      if (!esp_ptr_internal(sp + i)) break;
      uint32_t w = sp[i];
      if (esp_ptr_executable((const void*)w)) s_rec.stack[s_rec.nStack++] = w;
    }
    const char* r = info->reason;
    if (r && (esp_ptr_internal(r) || spi_flash_cache_enabled())) {
      size_t i = 0;
      for (; i < sizeof s_rec.reason - 1 && r[i]; i++) s_rec.reason[i] = r[i];
      s_rec.reason[i] = 0;
    }
    s_rec.task[0] = 0;
    if (spi_flash_cache_enabled()) {
      TaskHandle_t t = xTaskGetCurrentTaskHandle();
      const char* tn = t ? pcTaskGetName(t) : NULL;
      if (tn && esp_ptr_internal(tn)) {
        size_t i = 0;
        for (; i < sizeof s_rec.task - 1 && tn[i]; i++) s_rec.task[i] = tn[i];
        s_rec.task[i] = 0;
      }
    }
    s_rec.magic = PANIC_RECORD_MAGIC;
  }
  __real_esp_panic_handler(info);
}

/* Log and clear the record left by the panic that caused this boot, if any.
 * Any other reset leaves RTC no-init memory unreliable, so the record is only
 * trusted when the reset reason itself says panic/watchdog. */
void panicRecordReport(int resetWasPanic) {
  if (s_rec.magic != PANIC_RECORD_MAGIC) return;
  s_rec.magic = 0;
  if (!resetWasPanic) return;
  s_rec.reason[sizeof s_rec.reason - 1] = 0;
  char line[PANIC_RECORD_WORDS * 11 + 1];
  size_t n = 0;
  uint32_t cnt = s_rec.nStack > PANIC_RECORD_WORDS ? PANIC_RECORD_WORDS : s_rec.nStack;
  for (uint32_t i = 0; i < cnt; i++) {
    static const char hex[] = "0123456789abcdef";
    line[n++] = ' '; line[n++] = '0'; line[n++] = 'x';
    for (int b = 28; b >= 0; b -= 4) line[n++] = hex[(s_rec.stack[i] >> b) & 0xf];
  }
  line[n] = 0;
  s_rec.task[sizeof s_rec.task - 1] = 0;
  ESP_LOGE("panic", "last panic: %s in task %s pc 0x%08lx ra 0x%08lx sp 0x%08lx",
           s_rec.reason[0] ? s_rec.reason : "?", s_rec.task[0] ? s_rec.task : "?",
           (unsigned long)s_rec.pc,
           (unsigned long)s_rec.ra, (unsigned long)s_rec.sp);
  ESP_LOGE("panic", "last panic stack code words:%s", line);
}
