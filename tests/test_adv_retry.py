"""Exercise BLE memory-pressure retries without starting a radio."""
import os
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
src = next((root / 'BadgeFirmware').glob('*/esp32/main/ble_server.c')).read_text()
retry = src[src.index('static void retry_adv_event('):].split('#else', 1)[0]
mock = r'''
#include <assert.h>
#include <stdbool.h>
#define BLE_HS_HCI_ERR(x) (512+(x))
#define BLE_ERR_MEM_CAPACITY 7
#define BLE_HS_ENOMEM 6
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define ble_npl_time_ms_to_ticks32(x) (x)
struct ble_npl_event;
static int s_adv_retry;
static unsigned s_retry_count, scheduled, starts;
static bool s_synced=true, s_retry_ready=true, s_shutting_down;
static int ble_npl_callout_reset(int *timer, unsigned delay) {
    assert(timer==&s_adv_retry && delay==(500u << scheduled));
    ++scheduled;
    return 0;
}
static void start_advertising(void) { ++starts; }
'''
tests = r'''
int main(void) {
    retry_adv_if_low_memory(1);
    s_retry_ready=false;
    retry_adv_if_low_memory(519);
    s_retry_ready=true;
    assert(!scheduled);
    retry_adv_if_low_memory(519);
    assert(scheduled==1);
    s_shutting_down=true;
    retry_adv_event(0);
    retry_adv_if_low_memory(519);
    s_shutting_down=false;
    s_synced=false;
    retry_adv_event(0);
    retry_adv_if_low_memory(519);
    assert(!starts && scheduled==1);
    s_synced=true;
    retry_adv_event(0);
    assert(starts==1);
    for(int i=0;i<12;i++) retry_adv_if_low_memory(BLE_HS_ENOMEM);
    assert(scheduled==5);
    s_retry_count=0;
    retry_adv_event(0);
    assert(starts==1);
}
'''
with tempfile.TemporaryDirectory() as d:
    binary = Path(d) / 'retry.exe'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=c11', '-Wall', '-Werror',
                    '-x', 'c', '-', '-o', str(binary)],
                   input=mock + retry + tests, text=True, check=True)
    subprocess.run([str(binary)], check=True)
    print('PASS BLE retry timing, error filtering, shutdown and resync guards')
