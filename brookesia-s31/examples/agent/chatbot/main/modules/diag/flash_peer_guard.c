#ifdef VOCAT_FLASH_PEER_GUARD
#include "esp_attr.h"
#include "esp_cpu.h"
#include "esp_private/esp_ipc.h"

extern void spi_flash_op_block_func(void *arg);
extern esp_err_t __real_esp_ipc_call_nonblocking(uint32_t cpu, esp_ipc_func_t fn, void *arg);

// In IDF 6.1.0 the shared-cache path disables prediction on the initiator
// only. Stop speculation on the peer before it signals that flash may be
// suspended. IDF restores prediction on both cores after cache resume.
static void IRAM_ATTR vocat_flash_peer(void *arg)
{
    esp_cpu_branch_prediction_disable();
    spi_flash_op_block_func(arg);
}

esp_err_t IRAM_ATTR __wrap_esp_ipc_call_nonblocking(uint32_t cpu, esp_ipc_func_t fn, void *arg)
{
    return __real_esp_ipc_call_nonblocking(cpu, fn == spi_flash_op_block_func ? vocat_flash_peer : fn, arg);
}
#endif
