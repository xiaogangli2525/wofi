#pragma once
#include "muse_gallery.h"
#include "muse_wifi.h"
#include "muse_settings.h"
#include "mbedtls/base64.h"
#include <string.h>
#include <stdio.h>

/* Only called on the authenticated owner's command path. Base64 is framing,
 * not encryption. WiFi credentials must not enter the USB log. */
static inline bool badge_decode_text(const char *src,size_t n,char *dst,size_t cap) {
    size_t len=0;
    if (mbedtls_base64_decode((unsigned char*)dst,cap-1,&len,(const unsigned char*)src,n)!=0 || len>=cap || memchr(dst,0,len)) return false;
    dst[len]=0;
    return true;
}
static inline bool muse_blex_extra(const char *cmd,char *out,size_t cap) {
    if(cmd[0]!='O' && cmd[0]!='W')return false;
    snprintf(out,cap,"ERR syntax");
    if(!strcmp(cmd,"O?")) {
        uint8_t slots[MUSE_GALLERY_SLOTS];
        size_t n=muse_gallery_get_order(slots,sizeof(slots));
        size_t pos=snprintf(out,cap,"OK order ");
        for(size_t i=0;i<n && pos+2<cap;i++)pos+=snprintf(out+pos,cap-pos,"%02u",(unsigned)slots[i]);
    } else if(!strncmp(cmd,"O=",2)) {
        uint8_t slots[MUSE_GALLERY_SLOTS];
        size_t len=strlen(cmd+2);
        if(len%2 || !len || len>2*sizeof(slots))return true;
        for(size_t i=0;i<len;i+=2){
            unsigned a=cmd[i+2]-'0',b=cmd[i+3]-'0';
            if(a>9||b>9||a*10+b<1||a*10+b>MUSE_GALLERY_SLOTS)return true;
            slots[i/2]=a*10+b;
        }
        snprintf(out,cap,"%s",muse_gallery_set_order(slots,len/2)?"OK sorted":"ERR order");
    } else if(!strcmp(cmd,"WS")) {
        muse_wifi_ap_t ap; uint32_t gen=0;
        muse_wifi_scan_results(&ap,1,&gen);
        if(muse_wifi_scan()!=ESP_OK)snprintf(out,cap,"ERR scan busy");
        else snprintf(out,cap,"OK scan %lu",(unsigned long)gen);
    } else if(!strncmp(cmd,"WL",2)) {
        /* Return a single AP per reply; the phone checks the generation. */
        if(strlen(cmd)!=4 || cmd[2]<'0'||cmd[2]>'9'||cmd[3]<'0'||cmd[3]>'9')return true;
        unsigned i=10*(cmd[2]-'0')+cmd[3]-'0';
        if(i>=16)return true;
        if(muse_wifi_scanning()){snprintf(out,cap,"OK ap busy");return true;}
        muse_wifi_ap_t aps[16];uint32_t gen=0;
        int count=muse_wifi_scan_results(aps,16,&gen);
        if(count<=0 || i>=(unsigned)count){snprintf(out,cap,"OK ap %lu 0",(unsigned long)gen);return true;}
        unsigned char encoded[48]={0};size_t n=0;
        if(mbedtls_base64_encode(encoded,sizeof(encoded),&n,(unsigned char*)aps[i].ssid,strlen(aps[i].ssid)))return true;
        snprintf(out,cap,"OK ap %lu %d %d %d %s",(unsigned long)gen,count,aps[i].rssi,aps[i].secure?1:0,n?(char*)encoded:"-");
    } else if(!strcmp(cmd,"W?")) {
        muse_wifi_status_t w={0};muse_wifi_status(&w);
        unsigned char encoded[48]={0};size_t n=0;
        if(mbedtls_base64_encode(encoded,sizeof(encoded),&n,(unsigned char*)w.ssid,strlen(w.ssid)))return true;
        snprintf(out,cap,"OK wifi %d %d %s",(int)w.state,w.rssi,n?(char*)encoded:"-");
    } else if(!strncmp(cmd,"W=",2)) {
        const char *sep=strchr(cmd+2,',');
        if(!sep)return true;
        char ssid[MUSE_SSID_MAX+1]={0}, pass[MUSE_PASS_MAX+1]={0};
        if(badge_decode_text(cmd+2,sep-cmd-2,ssid,sizeof(ssid)) && ssid[0] &&
           badge_decode_text(sep+1,strlen(sep+1),pass,sizeof(pass)) && strlen(pass)>=8 && strlen(pass)<=63){
            muse_settings_set_wifi(ssid,pass);
            if(!muse_settings_wifi_on())muse_settings_set_wifi_on(true);
            snprintf(out,cap,"OK joining");
        }
        for(size_t i=0;i<sizeof(pass);i++)((volatile char*)pass)[i]=0;
    }
    return true;
}
