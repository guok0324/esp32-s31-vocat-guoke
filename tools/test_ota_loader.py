"""Host fault tests for the real OTA loader control flow, with no ESP or SD access.

Run "python -B tools/test_ota_loader.py" from a VS developer prompt or with cc on PATH.
"""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parents[1] / "brookesia-s31/examples/agent/ota_loader/main/main.c"

STUBS = r"""
#include <assert.h>
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int esp_err_t, esp_ota_handle_t, sdmmc_card_t, TickType_t, psa_hash_operation_t;
typedef struct { size_t size; } esp_partition_t;
static esp_partition_t slot;
static sdmmc_card_t card_stub;
static int failed_slot, selected, removed, restarted, applied, unmounted, chunks, opens, writes, aborted;
static enum failure { NONE, FLAG_IO, FILE_IO, NO_BUFFER, HASH_ERROR, CORRUPT, TOO_BIG,
                      BAD_FLAG, OPEN_FAIL, BEGIN_FAIL, WRITE_FAIL, END_FAIL } fault;

static FILE *open_stub(const char *path, const char *mode) {
    if (!strcmp(mode, "wb")) { applied++; return stdout; }
    if (strstr(path, "pending")) return stdin;
    chunks = 0;
    opens++;
    return fault == OPEN_FAIL ? NULL : stderr;
}
static char *flag_line(char *str, int length, FILE *file) {
    if (fault == FLAG_IO) return NULL;
    snprintf(str, length, "sha256=%064d\n", fault == CORRUPT);
    if (fault == BAD_FLAG) str[15] = 0;
    return str;
}
static size_t read_stub(void *p, size_t size, size_t n, FILE *file) {
    if ((fault == FILE_IO && chunks == 1) || chunks == 4) return 0;
    chunks++;
    return n;
}
static int select_slot(const esp_partition_t *part) {
    assert(part == &slot && !selected && !removed);
    selected++;
    return failed_slot;
}
static int discard(const char *path) {
    assert(selected && !failed_slot && !unmounted && strstr(path, "pending"));
    removed++;
    return 0;
}
static int write_stub(void) {
    writes++;
    return fault == WRITE_FAIL && writes == 2;
}
#define ESP_OK 0
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define esp_partition_find_first(...) (&slot)
#define mount_sd(out) ((*(out) = &card_stub), true)
#define esp_vfs_fat_sdcard_unmount(path,card) (++unmounted)
#define esp_ota_set_boot_partition select_slot
#define esp_ota_begin(...) (fault == BEGIN_FAIL)
#define esp_ota_write(...) write_stub()
#define esp_ota_abort(...) (++aborted)
#define esp_ota_end(...) (fault == END_FAIL)
#define esp_restart() (++restarted)
#define set_backlight(...) ((void)0)
#define set_periph_power(...) ((void)0)
#define vTaskDelay(...) ((void)0)
#define xTaskGetTickCount() 0
#define PSA_HASH_OPERATION_INIT 0
#define PSA_SUCCESS 0
#define psa_crypto_init() (fault == HASH_ERROR)
#define psa_hash_setup(...) 0
#define psa_hash_update(...) 0
#define psa_hash_finish(ctx,buf,len,out) ((*(out) = (len)), 0)
#define psa_hash_abort(...) ((void)0)
#define fopen open_stub
#define fgets flag_line
#define fread read_stub
#define feof(f) (chunks == 4)
#define ferror(f) ((f) == stdin ? fault == FLAG_IO : fault == FILE_IO)
#define fclose(f) 0
#define fputs(...) 0
#define remove discard
#define malloc(n) (fault == NO_BUFFER ? NULL : calloc(1, n))
"""

CASES = r"""
int main(void) {
    int runs = 0;
    for (int i = NONE; i <= END_FAIL; ++i) {
        for (failed_slot = 0; failed_slot < 2; ++failed_slot) {
            fault = (enum failure)i;
            selected = removed = restarted = applied = unmounted = chunks = opens = writes = aborted = 0;
            slot.size = fault == TOO_BIG ? 65535 : 0xBC0000;
            app_main();
            const int invalid = fault == TOO_BIG || fault == BAD_FLAG || fault == CORRUPT;
            const int stopped = fault == WRITE_FAIL || fault == END_FAIL;
            assert(unmounted == 1 && selected == !stopped);
            assert(restarted == (!failed_slot && !stopped));
            assert(removed == (!failed_slot && invalid));
            assert(applied == (!failed_slot && fault == NONE));
            assert(aborted == (fault == WRITE_FAIL));
            assert(writes == (fault == WRITE_FAIL ? 2 : fault == END_FAIL || fault == NONE ? 4 : 0));
            assert(opens <= 2);
            runs++;
        }
    }
    printf("OTA loader: %d simulated verification, write, fallback and boot cases passed\n", runs);
    return 0;
}
"""


def main():
    production = SOURCE.read_text(encoding="utf-8")
    # Keep GPIO, SD, crypto and boot selection mocked. Compile the actual decision code unchanged.
    constants = production[production.index("#define OTA_BIN_PATH"):production.index("static void set_backlight")]
    flow = production[production.index("static void boot_main_app("):]
    with tempfile.TemporaryDirectory() as temp:
        src = Path(temp) / "loader_test.c"
        exe = src.with_suffix(".exe" if os.name == "nt" else "")
        src.write_text(STUBS + constants + flow + CASES, encoding="utf-8")
        if shutil.which("cl"):
            command = ["cl", "/nologo", "/std:c11", "/utf-8", src.name, "/Fe:" + exe.name]
        else:
            command = ["cc", "-std=c11", src.name, "-o", exe.name]
        subprocess.run(command, check=True, cwd=temp)
        subprocess.run([str(exe)], check=True, cwd=temp, timeout=10)


if __name__ == "__main__":
    main()
