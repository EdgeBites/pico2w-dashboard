/* freertos_cli.c - FreeRTOS+CLI integration for webshell + serial
 * Vendored FreeRTOS_CLI handles command dispatch; this file registers
 * dash2 commands plus FreeRTOS stats. Works on both HTTP /shell and
 * USB CDC. Instant apply, no save, same as Setup.
 */
#include <string.h>
#include <stdio.h>

#include "FreeRTOS.h"
#include "task.h"
#include "FreeRTOS_CLI.h"

#include "dash_api.h"

// forward CLI callbacks
static BaseType_t cli_tasks(char *out, size_t len, const char *cmd) {
    (void)cmd;
    // vTaskList requires configUSE_STATS_FORMATTING_FUNCTIONS=1 (enabled)
    vTaskList(out);
    // ensure trailing newline
    size_t n = strlen(out);
    if (n && out[n-1] != '\n' && n+1 < len) { out[n++]='\n'; out[n]='\0'; }
    return pdFALSE;
}
static BaseType_t cli_runtime(char *out, size_t len, const char *cmd) {
    (void)cmd;
    vTaskGetRunTimeStats(out);
    size_t n = strlen(out);
    if (n && out[n-1] != '\n' && n+1 < len) { out[n++]='\n'; out[n]='\0'; }
    return pdFALSE;
}
static BaseType_t cli_heap(char *out, size_t len, const char *cmd) {
    (void)cmd;
    // xPortGetFreeHeapSize etc via br_ wrappers
    snprintf(out, len,
        "Free: %lu KB\nTotal: %lu KB\nMin: %lu KB\nLargest: %lu KB\n",
        (unsigned long)(br_free_heap()/1024),
        (unsigned long)(br_total_heap()/1024),
        (unsigned long)(br_min_free_heap()/1024),
        (unsigned long)(br_free_heap()/1024));
    return pdFALSE;
}
static BaseType_t cli_stack(char *out, size_t len, const char *cmd) {
    const char *param;
    BaseType_t plen;
    param = FreeRTOS_CLIGetParameter(cmd, 1, &plen);
    if (!param) {
        snprintf(out, len, "Usage: stack <task_name>\n");
        return pdFALSE;
    }
    char name[24];
    size_t n = plen < sizeof(name)-1 ? (size_t)plen : sizeof(name)-1;
    memcpy(name, param, n);
    name[n]='\0';
    TaskHandle_t h = xTaskGetHandle(name);
    if (!h) {
        snprintf(out, len, "Task not found: %s\n", name);
        return pdFALSE;
    }
    UBaseType_t hw = uxTaskGetStackHighWaterMark(h);
    snprintf(out, len, "%s high water: %u words (%u bytes)\n", name, (unsigned)hw, (unsigned)(hw*4));
    return pdFALSE;
}

static const CLI_Command_Definition_t xTasks = {"tasks","tasks: list tasks\r\n", cli_tasks, 0};
static const CLI_Command_Definition_t xRuntime = {"runtime","runtime: run time stats\r\n", cli_runtime, 0};
static const CLI_Command_Definition_t xHeapCli = {"heap","heap: heap info alias\r\n", cli_heap, 0};
static const CLI_Command_Definition_t xStack = {"stack","stack <task>: stack high water\r\n", cli_stack, 1};

void freertos_cli_init(void) {
    FreeRTOS_CLIRegisterCommand(&xTasks);
    FreeRTOS_CLIRegisterCommand(&xRuntime);
    FreeRTOS_CLIRegisterCommand(&xHeapCli);
    FreeRTOS_CLIRegisterCommand(&xStack);
    // Existing dash2 commands remain in webshell_port.c s_commands;
    // webshell_run falls back to FreeRTOS_CLIProcessCommand for these.
}
