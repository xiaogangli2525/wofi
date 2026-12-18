// Test doubles: RAM partition, no persisted preferences, no radio, no ROM.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <assert.h>
#include "muse_gallery.h"
typedef int esp_err_t, nvs_handle_t, portMUX_TYPE, esp_netif_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NVS_NOT_FOUND 1
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(l) ((void)0)
#define portEXIT_CRITICAL(l) ((void)0)
static uint64_t stored_effects=UINT64_MAX;
static bool nvs_enabled;
#define nvs_open(ns,mode,h) (nvs_enabled ? (*(h)=1,ESP_OK) : ESP_ERR_NVS_NOT_FOUND)
#define nvs_close(...) ((void)0)
#define nvs_get_u64(h,k,v) (!strcmp(k,"effects") ? (*(v)=stored_effects,0) : 1)
#define nvs_set_u64(h,k,v) (!strcmp(k,"effects") ? (stored_effects=(v),0) : 0)
#define nvs_get_blob(...) 1
#define nvs_set_blob(...) 0
#define nvs_erase_key(...) 0
#define nvs_commit(...) 0
#define vTaskDelay(x) ((void)0)
#define heap_caps_malloc(n,caps) malloc(n)
#define heap_caps_aligned_alloc(a,n,caps) malloc(n)
#define heap_caps_free free
#define esp_timer_get_time() 1LL
typedef struct { size_t size; } esp_partition_t;
static unsigned char storage[4*1024*1024];
static esp_partition_t partition={sizeof(storage)};
#define esp_partition_find_first(...) (&partition)
static bool fail_read;
#define esp_partition_read(p,i,b,n) (fail_read ? -1 : (memcpy(b,storage+(i),n),0))
static unsigned erases, decodes;
static bool corrupt_write;
static int flash_write(size_t offset,const uint8_t *src,size_t n){
    assert(offset+n<=sizeof(storage));
    for(size_t i=0;i<n;i++)storage[offset+i]&=src[i];
    if(corrupt_write)storage[offset]=0;
    return 0;
}
#define esp_partition_write(p,i,b,n) flash_write(i,b,n)
#define esp_partition_erase_range(p,i,n) (++erases,memset(storage+(i),255,n),0)
static bool badge_jpeg_decode(const uint8_t *p,size_t len,uint16_t *out) {
    ++decodes;
    return p && len>=64 && p[0]==255 && p[1]==216 && out;
}
typedef struct { int battery_pct,charging; } muse_power_t;
static muse_power_t muse_state_power(void){return (muse_power_t){72,0};}
static int brightness=70, sound=1;
#define muse_settings_brightness() brightness
#define muse_settings_set_brightness(v) (brightness=(v))
#define muse_settings_speaker_on() sound
#define muse_settings_set_speaker_on_by(v,by) (sound=(v))
#define muse_state_set_asleep(v) ((void)0)
static bool ble_busy;
#define muse_blex_upload_busy() ble_busy
typedef struct {
    void *user_ctx;
    const char *host,*marker,*query;
    size_t content_len,read;
    unsigned char *body;
} httpd_req_t;
static int code;
static char response[66000];
static int copy(char *buf,size_t n,const char *s){
    return snprintf(buf,n,"%s",s)<(int)n ? ESP_OK:ESP_FAIL;
}
static int httpd_req_get_hdr_value_str(httpd_req_t *r,const char *k,char *out,size_t n){
    return copy(out,n,!strcmp(k,"Host")?r->host:!strcmp(k,"X-Wofi")?r->marker:"image/jpeg");
}
#define httpd_req_get_url_query_str(r,s,n) copy(s,n,(r)->query)
#define httpd_resp_set_hdr(...) ((void)0)
#define httpd_resp_set_type(...) ((void)0)
#define httpd_resp_set_status(r,s) (code=atoi(s))
#define httpd_resp_sendstr(r,s) copy(response,sizeof(response),s)
static int httpd_resp_send(httpd_req_t *r,const char *s,size_t n){
    assert(n<=sizeof(response));memcpy(response,s,n);return ESP_OK;
}
static int httpd_req_recv(httpd_req_t *r,char *s,size_t n){
    if(n>19)n=19;
    memcpy(s,r->body+r->read,n);r->read+=n;return n;
}
const uint8_t _binary_console_html_start[]={0},_binary_console_html_end[]={0};
