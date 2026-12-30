#ifndef LCONTAINER_OS_H
#define LCONTAINER_OS_H

#include "lube_plugin.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    int supported;
    int nested_virt_supported;
    int min_cpus;
    int max_cpus;
    uint64_t min_mem_bytes;
    uint64_t max_mem_bytes;
    char backend[64];
} LcVzCaps;

typedef struct {
    const char *id;
    const char *name;
    const char *vm_dir;
    const char *disk_path;
    const char *data_disk_path;
    const char *iso_path;
    const char *provision_iso_path;
    const char *efivars_path;
    const char *machine_id_path;
    const char *mac_addr;
    const char *share_host_path;
    const char *share_tag;
    int share_readonly;
    int cpus;
    uint64_t mem_bytes;
    int width;
    int height;
    int graphics;
    int audio;
    int show_display;
    int nested_virt;
    int spice_clipboard;
    int vsock;
    const char *console_log_path;
} LcVzStartCfg;

typedef struct {
    int found;
    int state;          /* 0=stopped, 1=starting, 2=running, 3=paused, 4=stopping, 5=error */
    int has_display;
    int display_visible;
    int cpus;
    uint64_t mem_bytes;
    double uptime_sec;
    uint64_t serial_bytes;
    char state_str[32];
    char mac_addr[32];
    char last_error[512];
} LcVzStatus;

#if defined(__APPLE__)
void vz_darwin_caps(LcVzCaps *out);
int vz_darwin_start(const LcVzStartCfg *cfg, char *err_buf, size_t err_cap);
int vz_darwin_stop(const char *id, int force, char *err_buf, size_t err_cap);
int vz_darwin_pause(const char *id, char *err_buf, size_t err_cap);
int vz_darwin_resume(const char *id, char *err_buf, size_t err_cap);
int vz_darwin_status(const char *id, LcVzStatus *out);
int vz_darwin_list(char ids_out[][128], LcVzStatus stats_out[], int max_items);
int vz_darwin_show_display(const char *id, const char *title, char *err_buf, size_t err_cap);
int vz_darwin_hide_display(const char *id);
int vz_darwin_send_keys(const char *id, const char *combo, char *err_buf, size_t err_cap);
int vz_darwin_screenshot(const char *id, const char *out_png, char *err_buf, size_t err_cap);
int vz_darwin_read_serial(const char *id, char *out_buf, size_t out_cap, size_t *out_len);
int vz_darwin_write_serial(const char *id, const char *data, size_t len);
void vz_darwin_shutdown_all(void);
#endif

/* Pure C99 disk/ISO/ESP bindings implemented in lc_disk.c */
void lc_register_disk_funcs(LubePlugin *plugin, const LubeAPI *api);
uint32_t lc_crc32(uint32_t init, const uint8_t *buf, size_t len);
uint32_t lc_crc32c(uint32_t init, const uint8_t *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif
