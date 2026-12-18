// The gallery and Cast share immutable artwork, never the image or animation clock.
#include "muse_gallery_fx.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include <math.h>

enum { BREATH = 1, STARS = 2, SNOW = 4, HEARTS = 8, RING = 16 };
enum sprite { GOLD, ICE, HEART, MINI, FLAKE, MOTE, SPRITES };
static const uint8_t size[SPRITES] = {36, 24, 40, 28, 24, 8};
static lv_image_dsc_t sprites[SPRITES];

static float sat(float v)
{
    return v < 0 ? 0 : v > 1 ? 1 : v;
}

// Bake straight-alpha ARGB only once, before the first draw. The glow needs
// intermediate alpha even though the final display is RGB565.
static uint32_t pixel(enum sprite id, float x, float y)
{
    float sx = x;
    x = fabsf(x);
    float r = sqrtf(x*x + y*y);
    float glow = sat(1 - r);
    glow *= glow;
    float a, white;
    uint32_t tint;
    if (id == HEART || id == MINI) {
        // Two circular lobes with tangent edges converging at the point.
        float u = x - .37f, v = y + .22f;
        float d = (v > u ? (u+v)*.707107f : sqrtf(u*u+v*v)) - .5f;
        float rim = sat(1 - fabsf(d+.05f)*11);
        float dx = sx+.46f, dy = y+.45f;
        float shine = sat(1 - 58*(dx*dx + dy*dy));
        float halo = sat(1 - 5*fmaxf(d,0));
        a = halo*halo * (.72f + .28f*sat(-d*14));
        white = .08f + .8f*rim + .92f*shine + .23f*sat(y+.15f);
        tint = 0xff198e;
    } else if (id == FLAKE) {
        // Fold the plane onto the nearest of six rays, with two pairs of barbs.
        y = fabsf(y);
        float h = .8660254f*x + .5f*y;
        float u = fmaxf(y,h), v = y > h ? x : fabsf(.5f*x-.8660254f*y);
        float fork = fminf(fabsf(u-v-.36f),fabsf(u-v-.58f));
        float d = fminf(v, fmaxf(fork*.707107f,v-.19f));
        a = sat((.109f-d)*12) * sat((.99f-u)*10) + glow*.48f;
        white = .25f + .7f*glow;
        tint = 0x80daff;
    } else if (id == MOTE) {
        a = sat((.7f-r)*3) + .4f*glow;
        white = .86f;
        tint = 0x64ceff;
    } else {
        // Narrow tapered rays, soft bloom and a white-hot center.
        y = fabsf(y);
        float ray = fmaxf(1-y-x*(5+28*y), 1-x*1.35f-y*(5+28*x));
        a = .84f*glow + sat(ray*2.7f);
        white = sat(1-r*4) + sat(ray*1.7f);
        tint = id == GOLD ? 0xffac16 : 0x71cdff;
    }
    white = sat(white);
    unsigned red = tint >> 16, green = (tint >> 8) & 255, blue = tint & 255;
    return ((uint32_t)(255*sat(a)) << 24) |
           ((uint32_t)(red+(255-red)*white) << 16) |
           ((uint32_t)(green+(255-green)*white) << 8) |
           (uint32_t)(blue+(255-blue)*white);
}

static void prepare_sprites(void)
{
    if (sprites[0].data) return;
    size_t count = 0;
    for (int i=0; i<SPRITES; i++) count += size[i]*size[i];
    uint32_t *p = heap_caps_aligned_alloc(16, count*sizeof(*p), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!p) {
        ESP_LOGW("gallery_fx", "No sprite cache; using simple particles");
        return;
    }
    for (int i=0; i<SPRITES; i++) {
        int n = size[i];
        sprites[i] = (lv_image_dsc_t){
            .header = {.magic=LV_IMAGE_HEADER_MAGIC, .cf=LV_COLOR_FORMAT_ARGB8888,
                       .w=n, .h=n, .stride=n*4},
            .data_size=n*n*4, .data=(const uint8_t *)p
        };
        for (int y=0; y<n; y++) {
            for (int x=0; x<n; x++) {
                *p++ = pixel(i, (2*x+1-n)/(float)n, (2*y+1-n)/(float)n);
            }
        }
    }
}

static void stamp(lv_layer_t *layer, enum sprite id, int x, int y, int opa)
{
    if (opa < 3) return;
    if (!sprites[id].data) {
        lv_draw_line_dsc_t dot;
        lv_draw_line_dsc_init(&dot);
        dot.p1.x=x; dot.p1.y=y; dot.p2.x=x; dot.p2.y=y+1;
        dot.round_start=dot.round_end=1;
        dot.width=id==MOTE ? 3 : 6;
        dot.color=lv_color_hex(id==HEART || id==MINI ? 0xff409e : 0xfffaff);
        dot.opa=opa;
        lv_draw_line(layer,&dot);
        return;
    }
    int h = size[id]/2;
    lv_area_t box = {x-h,y-h,x+h-1,y+h-1};
    lv_draw_image_dsc_t draw;
    lv_draw_image_dsc_init(&draw);
    draw.src = &sprites[id];
    draw.opa = opa;
    lv_draw_image(layer,&draw,&box);
}

static int wave(int angle)
{
    return lv_trigo_sin((angle%360 + 360)%360)*1000/LV_TRIGO_SIN_MAX;
}

// LVGL 9.5 schedules a full disk for each arc. Clip before enqueueing so
// software masks only visit the current segment and its antialiased fringe.
static void ring_arc(lv_layer_t *layer, const lv_draw_arc_dsc_t *d)
{
    lv_area_t saved = layer->_clip_area;
    lv_area_t a;
    lv_draw_arc_get_area(d->center.x, d->center.y, d->radius, d->start_angle,
                         d->end_angle, d->width, false, &a);
    lv_area_increase(&a, 3, 3);
    a.x1 = LV_MAX(a.x1, saved.x1);
    a.y1 = LV_MAX(a.y1, saved.y1);
    a.x2 = LV_MIN(a.x2, saved.x2);
    a.y2 = LV_MIN(a.y2, saved.y2);
    if (a.x1 > a.x2 || a.y1 > a.y2) return;
    layer->_clip_area = a;
    lv_draw_arc(layer, d);
    layer->_clip_area = saved;
}

static void light_ring(lv_layer_t *layer, int cx, int cy, int r, uint32_t t)
{
    lv_draw_arc_dsc_t d;
    lv_draw_arc_dsc_init(&d);
    d.center.x=cx; d.center.y=cy;
    int phase = (t/26)%360;
    // A subdued spill inside the rim and a thin, saturated core.
    for (int pass=0; pass<2; pass++) {
        int step = pass ? 10 : 30;
        d.width = pass ? 4 : 10;
        d.radius = r;
        d.opa = pass ? 245 : 48;
        for (int i=0; i<360; i+=step) {
            d.start_angle=(phase+i)%360;
            d.end_angle=(phase+i+step+1)%360;
            d.color=lv_color_hsv_to_rgb(i,pass ? 83 : 96,100);
            ring_arc(layer,&d);
        }
    }
    // The comet moves independently of the underlying hue cycle.
    int head = (318 + t/14)%360;
    d.color=lv_color_hex(0xffffff);
    d.radius=r; // share the outer mask with the other two passes
    d.width=2;
    for (int i=0; i<4; i++) {
        d.start_angle=(head+360-8*(i+1))%360;
        d.end_angle=(head+360-8*i)%360;
        d.opa=240-60*i;
        ring_arc(layer,&d);
    }
    stamp(layer,ICE,cx+(r-5)*wave(head+90)/1000,cy+(r-5)*wave(head)/1000,255);
}

void muse_gallery_fx_draw(lv_event_t *event)
{
    const muse_gallery_fx_t *fx = lv_event_get_user_data(event);
    if (!(fx->mask & (STARS|SNOW|HEARTS|RING))) return;
    lv_layer_t *layer = lv_event_get_layer(event);
    lv_area_t bounds;
    lv_obj_get_coords(lv_layer_top(), &bounds);
    int cx = (bounds.x1 + bounds.x2 + 1) / 2, cy = (bounds.y1 + bounds.y2 + 1) / 2;
    int r = LV_MIN(lv_area_get_width(&bounds), lv_area_get_height(&bounds)) / 2 - 3;
    if (r < 32) return;
    uint32_t t = fx->ms; // constant across all strips of a frame

    if (fx->mask & SNOW) {
        for (int i=0; i<24; i++) {
            int period=5600+(i%5)*920;
            int p=(t+i*1877u)%period*1000/period;
            bool crystal = i%6==0;
            int lane = crystal ? (i%12 ? 1 : -1)*(i<12 ? 64 : 77) : (i*73+39)%174-87;
            int x=r*lane/100+wave(i*90+p/2)/75;
            int y=r*(p-500)/500;
            int dist=x*x+y*y;
            if (dist >= r*r) continue;
            int opacity=LV_MIN(125+i%4*34, (r*r-dist)*1100/(r*r));
            // Fade near the face without an abrupt change at a fixed radius.
            opacity = opacity*(40+LV_MIN(60,dist*150/(r*r)))/100;
            stamp(layer,crystal ? FLAKE : MOTE,cx+x,cy+y,opacity);
        }
    }
    if (fx->mask & STARS) {
        for (int i=0; i<10; i++) {
            uint32_t age=t+419u*i;
            int p=age%3200;
            if (p>=1800) continue;
            int pulse=wave(p*180/1800);
            int a=100+(i*73+(age/3200%235)*37)%235;
            int radius=r*(68+(i*17)%22)/100;
            stamp(layer,i%2 ? ICE : GOLD,cx+radius*wave(a+90)/1000,
                  cy+radius*wave(a)/1000,255*pulse/1000);
        }
    }
    if (fx->mask & HEARTS) {
        // Arc up the right side instead of passing through the portrait.
        for (int i=0; i<4; i++) {
            int p=(t+i*1450u)%5800*1000/5800;
            int a=58-p*116/1000;
            int radius=r*(78+wave(i*90+p/2)/154)/100;
            int opacity=LV_MIN(255,LV_MIN(p,1000-p)*2);
            stamp(layer,i%2 ? MINI : HEART,cx+radius*wave(a+90)/1000,
                  cy+radius*wave(a)/1000,opacity);
        }
    }
    if (fx->mask & RING) light_ring(layer,cx,cy,r,t);
}

void muse_gallery_fx_tick(muse_gallery_fx_t *fx, lv_obj_t *image, unsigned settings, bool paused)
{
    if (paused) {
        fx->last = 0;
        return;
    }
    if (settings >= 96) settings = 0;
    unsigned mask = settings & 31;
    if (!mask && !fx->mask) return;

    uint32_t now = lv_tick_get();
    uint32_t elapsed = fx->last ? LV_MIN(now - fx->last, 200u) : 0;
    fx->last = now;
    fx->budget += elapsed;
    fx->ms += (elapsed << (settings >> 5)) / 2;
    const unsigned frame_ms = (mask & RING) ? 80 : 50;
    if (elapsed && fx->budget < frame_ms && mask == fx->mask) return;
    fx->budget %= frame_ms;

    unsigned old = fx->mask;
    if ((mask & 30) && !(old & 30)) prepare_sprites();
    fx->mask = mask;
    if ((mask | old) & BREATH) {
        int zoom = (mask & BREATH) ? 1000 + wave((fx->ms % 4000) * 360 / 4000 + 270) : 0;
        lv_image_set_scale(image, fx->base_scale + fx->base_scale * zoom / 32000);
    }
    if ((mask | old) & 30) lv_obj_invalidate(image);
    if (!mask) fx->last = 0;
}
