
static unsigned char jpg[65516]={0xff,0xd8};
static const char *host=AP_HOST,*marker="1";
static int call(enum route route,const char *q,size_t n){
    httpd_req_t r={.user_ctx=(void *)(intptr_t)route,.host=host,.marker=marker,.query=q,
                   .content_len=n,.body=jpg};
    code=200;
    esp_err_t rc=api(&r);
    assert((code==200)==(rc==ESP_OK));
    return code;
}
int main(void){
    static uint16_t pixels[466*466];
    jpeg_reader_t reader={.out=pixels};
    JDEC decoder={.device=&reader};
    JRECT edge={464,465,464,465};
    uint8_t rgb[]={255,0,0, 0,255,0, 0,0,255, 255,255,255};
    assert(jpeg_output(&decoder,rgb,&edge) && reader.pixels==4);
    assert(pixels[464*466+464]==0xf800 && pixels[464*466+465]==0x07e0);
    assert(pixels[465*466+464]==0x001f && pixels[465*466+465]==0xffff);
    edge.right=466;
    assert(!jpeg_output(&decoder,rgb,&edge) && reader.pixels==4);
    memset(storage,255,sizeof(storage));
    muse_gallery_start();
    assert(muse_gallery_crc16("123456789",9)==0xcbf43926u);
    assert(call(STATE,"",0)==403);
    assert(call(PREPARE,"23",0)==403);
    online=true;remain=600;
    host="other";assert(call(STATE,"",0)==403);host=AP_HOST;
    marker="";assert(call(STATE,"",0)==403);marker="1";
    assert(call(STATE,"",0)==200 && strstr(response,"\"available\":16777215"));
    assert(call(CONTROL,"B19",0)==409);
    assert(muse_gallery_effects()==32 && call(CONTROL,"E51",0)==409);
    nvs_enabled=true;
    assert(call(CONTROL,"E96",0)==409 && call(CONTROL,"E",0)==409);
    assert(call(CONTROL,"E51",0)==200 && stored_effects==51);
    s_effects=32;load_preferences();
    assert(muse_gallery_effects()==51);
    assert(call(STATE,"",0)==200 && strstr(response,"\"effects\":51"));
    assert(call(CONTROL,"E95",0)==200 && call(CONTROL,"E32",0)==200);
    nvs_enabled=false;
    assert(call(CONTROL,"B88",0)==200 && brightness==88);
    assert(call(CONTROL,"M1",0)==200 && sound==0);
    assert(call(CONTROL,"R3601",0)==409);
    assert(call(CONTROL,"R10",0)==200 && muse_gallery_carousel()==10);
    assert(call(CONTROL,"D1",0)==409);
    assert(call(ADD,"0,00000000",64)==400);
    assert(call(ADD,"25,00000000",64)==400);
    assert(call(ADD,"24,00",64)==400);
    assert(call(ADD,"1,00000000",65517)==413);
    assert(call(ADD,"1,00000000",64)==400);
    jpg[65514]=255;jpg[65515]=217;
    char ref[32];
    uint32_t crc=muse_gallery_crc16(jpg,sizeof(jpg));
    snprintf(ref,sizeof(ref),"24,%08x",(unsigned)crc);
    ble_busy=true;assert(call(ADD,ref,sizeof(jpg))==409);ble_busy=false;
    assert(call(ADD,ref,sizeof(jpg))==200 && !muse_gallery_active());
    assert(erases==0 && decodes==1 && s_pending);
    assert(call(PREPARE,"24",0)==409);
    assert(call(PREPARE,"25",0)==400);
    assert(call(PREPARE,"23",0)==200 && erases==0);
    s_writing=true;
    assert(!muse_gallery_prepare_slot(23) && s_writing);
    s_writing=false;
    s_index[0].magic=GALLERY_MAGIC;
    assert(!muse_gallery_prepare_slot(LEGACY_SLOTS+1) && erases==0);
    s_index[0].magic=0;
    assert(call(ADD,ref,sizeof(jpg))==409);
    assert(!muse_gallery_add_jpeg(24,jpg,sizeof(jpg)));
    assert(call(IMAGE,ref,0)==200 && !memcmp(response,jpg,sizeof(jpg)));
    assert(call(REMOVE,ref,0)==409); // last image
    assert(call(CONTROL,"S24",0)==200 && muse_gallery_current_slot()==24);
    assert(decodes==1 && !s_pending);
    // A torn write can leave the very last byte dirty under a blank header.
    storage[slot_off(23)+PAGE_BYTES-1]=0;
    snprintf(ref,sizeof(ref),"23,%08x",(unsigned)crc);
    corrupt_write=true;
    assert(call(ADD,ref,sizeof(jpg))==409 && erases==1);
    assert(!muse_gallery_slot_has(23) && !s_pending);
    corrupt_write=false;
    assert(call(ADD,ref,sizeof(jpg))==200 && erases==2 && s_pending);
    assert(muse_gallery_clear(23) && !s_pending && erases==3);
    assert(call(ADD,ref,sizeof(jpg))==200 && erases==3);
    assert(muse_gallery_store_jpeg(23,jpg,sizeof(jpg)) && !s_pending);
    unsigned before=decodes;
    assert(muse_gallery_select(23) && decodes==before+1);
    assert(muse_gallery_select(24) && muse_gallery_clear(23));
    storage[slot_off(23)+PAGE_BYTES-1]=0;
    unsigned prior=erases;
    ble_busy=true;assert(call(PREPARE,"23",0)==409);ble_busy=false;
    fail_read=true;assert(call(PREPARE,"23",0)==409);fail_read=false;
    assert(erases==prior);
    assert(call(PREPARE,"23",0)==200 && erases==prior+1);
    assert(call(PREPARE,"23",0)==200 && erases==prior+1);
    assert(call(ADD,ref,sizeof(jpg))==200 && erases==prior+1);
    assert(muse_gallery_clear(23));
    snprintf(ref,sizeof(ref),"24,%08x",(unsigned)crc);
    for(int i=1;i<24;i++)assert(muse_gallery_add_jpeg(i,jpg,sizeof(jpg)));
    assert(call(STATE,"",0)==200 && strstr(response,"\"id\":24"));
    assert(call(REMOVE,ref,0)==409); // active
    assert(call(CONTROL,"S1",0)==200);
    assert(call(REMOVE,"24,00000000",0)==409); // stale
    assert(call(REMOVE,ref,0)==200 && !muse_gallery_slot_has(24));
    stop=true;assert(call(CONTROL,"S1",0)==403);
    // Real baseline header checker, before the substituted ROM decode.
    uint8_t b[64]={255,216,255,192,0,17,8,1,210,1,210,3,1,34,0,2,17,1,3,17,1,
                   255,218,0,12,3,[62]=255,[63]=217};
    assert(jpeg_header(b,64));b[3]=194;assert(!jpeg_header(b,64));
    puts("PASS gallery storage, controls, HTTP handlers, lifecycle guards and JPEG header");
}
