#include "ap_ui.h"
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
#include "bsp_display_perf.h"
#endif
#include "ap_confetti.h"
#include "ap_miniapp_qr.h"
#include "bsp_display.h"
#include "esp_timer.h"
#include "lvgl.h"
#include "src/draw/lv_draw_private.h"
#include "src/draw/sw/lv_draw_sw.h"
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdatomic.h>
#include <string.h>
LV_FONT_DECLARE(ap_font_14); LV_FONT_DECLARE(ap_font_15); LV_FONT_DECLARE(ap_font_16);
LV_FONT_DECLARE(ap_font_18); LV_FONT_DECLARE(ap_font_20); LV_FONT_DECLARE(ap_font_22);
LV_FONT_DECLARE(ap_font_26); LV_FONT_DECLARE(ap_font_48);
#define BG 0x0b0f14
#define WHITE 0xeaf0f8
#define GRAY 0xa7b2c0
#define MUTED 0x6c7888
#define BLUE 0x4da3ff
#define GREEN 0x3dd68c
#define RED 0xff5a5f
#define AMBER 0xffb547
static lv_obj_t *canvas;
static lv_timer_t *timer;
static ap_ui_model_t model;
static ap_confetti_t confetti;
static ap_ui_metrics_t metrics;
/* One existing-sized slot: latest direction plus a logical entry boundary.
 * present/burst/cancel are coordinator-only; timer and synchronous quiesce use
 * the LVGL lock. No extra model, generation queue or render timer. */
enum { BURST_DIRECTION_MASK=3, BURST_RESET=4 };
static atomic_int pending_burst;
_Static_assert(sizeof(pending_burst)==sizeof(int),"same pending burst budget");
static uint64_t entered_ms;
/* One timer batch may be pending. A second tick before refresh uses a single
 * full invalidation instead of appending another 16 regions to LVGL's 32 slots. */
static bool dirty_pending;
typedef struct { int16_t x1,y1,x2,y2; } dirty_band_t;
#define DIRTY_BANDS 16u
#define DIRTY_BAND_HEIGHT 20
typedef struct {
  const lv_font_t *font;
  char text[49];
  int16_t top, left, right, bottom, origin_x, origin_y, advance;
} ink_line_t;
static struct { bool valid; ink_line_t group, number; } honor;
_Static_assert(sizeof(confetti)+sizeof(honor)+sizeof(metrics)+sizeof(dirty_pending) < 3072, "honor animation state budget");
_Static_assert(sizeof(dirty_band_t)*DIRTY_BANDS==128,"bounded dirty-region stack scratch");
_Static_assert(LV_USE_OS==LV_OS_NONE && LV_DRAW_SW_DRAW_UNIT_CNT==1,
    "bounded primitive cleanup uses the locked single synchronous SW renderer");
_Static_assert(LVGL_VERSION_MAJOR==9 && LVGL_VERSION_MINOR==5 && LVGL_VERSION_PATCH==0,
    "direct canvas adapter binds LVGL 9.5.0 task and raster semantics");
_Static_assert(!LV_DRAW_TRANSFORM_USE_MATRIX && !LV_USE_VECTOR_GRAPHIC && !LV_USE_FREETYPE && !LV_USE_PARALLEL_DRAW_DEBUG,
    "direct canvas adapter excludes transformed/vector/font backend lifetimes");
#ifdef ESP_PLATFORM
_Static_assert(sizeof(lv_draw_task_t)==92,"locked ESP32-C3 draw task ABI");
#endif
static uint64_t now_ms(void) { return (uint64_t)esp_timer_get_time()/1000; }
/* DRAW_MAIN is invoked for each four-row partial buffer. Reject primitives
 * outside this task-creation clip before LVGL allocates/copies a draw task.
 * Keep their original geometry: clipping coordinates here would change line
 * end caps, glyph alignment and triangle antialiasing at strip boundaries. */
static bool intersects_clip(const lv_layer_t *layer,int x1,int y1,int x2,int y2) {
  const lv_area_t *clip=&layer->_clip_area;
  return x1<=clip->x2&&x2>=clip->x1&&y1<=clip->y2&&y2>=clip->y1;
}
/* Capability belongs to one actual DRAW_MAIN strip, never persistent state.
 * Only task readiness can change inside our fixed primitive helpers. */
typedef struct { lv_layer_t *layer; bool direct; } draw_context_t;
static bool canvas_plain(void) {
  lv_area_t coords;lv_obj_get_coords(canvas,&coords);
  return coords.x1==0&&coords.y1==0&&coords.x2==239&&coords.y2==319&&
      !lv_obj_has_flag(canvas,LV_OBJ_FLAG_HIDDEN)&&
      !lv_obj_get_style_clip_corner(canvas,LV_PART_MAIN)&&
      lv_obj_get_style_radius(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_opa(canvas,LV_PART_MAIN)==LV_OPA_COVER&&
      lv_obj_get_style_opa_layered(canvas,LV_PART_MAIN)==LV_OPA_COVER&&
      lv_obj_get_style_blend_mode(canvas,LV_PART_MAIN)==LV_BLEND_MODE_NORMAL&&
      lv_obj_get_style_transform_width(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_transform_height(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_translate_x(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_translate_y(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_translate_radial(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_transform_rotation(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_transform_skew_x(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_transform_skew_y(canvas,LV_PART_MAIN)==0&&
      lv_obj_get_style_transform_scale_x(canvas,LV_PART_MAIN)==256&&
      lv_obj_get_style_transform_scale_y(canvas,LV_PART_MAIN)==256;
}
static draw_context_t draw_context(lv_event_t *event) {
  draw_context_t ctx={.layer=lv_event_get_layer(event)};lv_layer_t *layer=ctx.layer;
  if(!canvas||lv_event_get_code(event)!=LV_EVENT_DRAW_MAIN||lv_event_get_target_obj(event)!=canvas||!layer)return ctx;
  lv_display_t *display=lv_obj_get_display(canvas);lv_draw_buf_t *buffer=lv_display_get_buf_active(display);
  if(!buffer||!buffer->data||layer->parent||layer->draw_buf!=buffer||
      layer->color_format!=LV_COLOR_FORMAT_RGB565||buffer->header.cf!=LV_COLOR_FORMAT_RGB565||
      layer->opa!=LV_OPA_COVER||lv_display_get_render_mode(display)!=LV_DISPLAY_RENDER_MODE_PARTIAL||
      lv_draw_get_unit_count()!=1||lv_display_get_tile_cnt(display)!=1||
      lv_draw_sw_get_blend_handler(LV_COLOR_FORMAT_RGB565)||
      lv_obj_has_flag(canvas,LV_OBJ_FLAG_SEND_DRAW_TASK_EVENTS)||!canvas_plain())return ctx;
  int width=lv_area_get_width(&layer->buf_area),height=lv_area_get_height(&layer->buf_area);
  const lv_area_t *clip=&layer->_clip_area,*area=&layer->buf_area;
  if(width<=0||width>240||height<=0||height>320||buffer->header.w<(unsigned)width||
      buffer->header.h<(unsigned)height||buffer->header.stride<(unsigned)width*2||
      (uint64_t)buffer->header.stride*(unsigned)height>buffer->data_size||
      clip->x1>clip->x2||clip->y1>clip->y2||clip->x1<area->x1||clip->y1<area->y1||
      clip->x2>area->x2||clip->y2>area->y2)return ctx;
  ctx.direct=true;return ctx;
}
static bool direct_ready(const draw_context_t *ctx) {
  if(!ctx->direct)return false;
  if(ctx->layer->draw_task_head)lv_draw_dispatch();
  /* Never bypass WAITING/IN_PROGRESS/BLOCKED (or still-finished) tasks.
   * Public fallback may finish them; the next primitive checks again. */
  return ctx->layer->draw_task_head==NULL;
}
static void direct_task(lv_draw_task_t *task,const draw_context_t *ctx,
                        lv_draw_task_type_t type,void *descriptor,const lv_area_t *area) {
  memset(task,0,sizeof(*task));task->type=type;task->area=*area;task->_real_area=*area;
  task->clip_area=ctx->layer->_clip_area;task->target_layer=ctx->layer;
  task->state=LV_DRAW_TASK_STATE_IN_PROGRESS;task->draw_dsc=descriptor;task->opa=ctx->layer->opa;
  ((lv_draw_dsc_base_t *)descriptor)->layer=ctx->layer;
  /* This task is synchronous stack storage. It is never linked, finalized,
   * handed to cleanup or retained by any of the four supported SW routines. */
}
static void rect(draw_context_t *ctx,int x,int y,int w,int h,uint32_t color) {
  lv_layer_t *layer=ctx->layer;
  if(w<=0||h<=0||!intersects_clip(layer,x,y,x+w-1,y+h-1))return;
  lv_area_t a={x,y,x+w-1,y+h-1};
  if(direct_ready(ctx)){
    lv_draw_fill_dsc_t d;lv_draw_fill_dsc_init(&d);d.color=lv_color_hex(color);
    lv_draw_task_t task;direct_task(&task,ctx,LV_DRAW_TASK_TYPE_FILL,&d,&a);
    lv_draw_sw_fill(&task,&d,&a);return;
  }
  lv_draw_rect_dsc_t d;lv_draw_rect_dsc_init(&d);d.bg_color=lv_color_hex(color);d.radius=0;
  lv_draw_rect(layer,&d,&a);
  /* The locked single SW renderer finishes synchronously; LVGL frees finished
   * tasks at the next dispatch. Do that before the next visible primitive is
   * allocated, rather than relying on off-clip tasks to trigger cleanup. */
  lv_draw_dispatch();
}
static void line(draw_context_t *ctx,int x1,int y1,int x2,int y2,int width,uint32_t color) {
  lv_layer_t *layer=ctx->layer;
  /* Match lv_draw_line's conservative task bounds, including its full width
   * allowance on both sides, rather than estimating rasterized coverage. */
  if(!intersects_clip(layer,(x1<x2?x1:x2)-width,(y1<y2?y1:y2)-width,
      (x1>x2?x1:x2)+width,(y1>y2?y1:y2)+width))return;
  lv_draw_line_dsc_t d;lv_draw_line_dsc_init(&d);d.p1.x=x1;d.p1.y=y1;d.p2.x=x2;d.p2.y=y2;
  d.width=width;d.color=lv_color_hex(color);
  if(direct_ready(ctx)){
    lv_area_t a={(x1<x2?x1:x2)-width,(y1<y2?y1:y2)-width,
        (x1>x2?x1:x2)+width,(y1>y2?y1:y2)+width};
    lv_draw_task_t task;direct_task(&task,ctx,LV_DRAW_TASK_TYPE_LINE,&d,&a);
    lv_draw_sw_line(&task,&d);return;
  }
  lv_draw_line(layer,&d);lv_draw_dispatch();
}
static void text(draw_context_t *ctx,const char *value,const lv_font_t *font,int x,int y,int width,uint32_t color,bool center) {
  lv_layer_t *layer=ctx->layer;
  if(!intersects_clip(layer,x,y,x+width-1,y+font->line_height-1))return;
  lv_draw_label_dsc_t d;lv_draw_label_dsc_init(&d);d.font=font;d.color=lv_color_hex(color);
  d.text=value;d.text_local=1;d.align=center?LV_TEXT_ALIGN_CENTER:LV_TEXT_ALIGN_LEFT;d.flag=LV_TEXT_FLAG_EXPAND;
  lv_area_t a={x,y,x+width-1,y+font->line_height-1};
  bool fixed_font=font==&ap_font_14||font==&ap_font_15||font==&ap_font_16||font==&ap_font_18||
      font==&ap_font_20||font==&ap_font_22||font==&ap_font_26||font==&ap_font_48;
  if(value&&value[0]&&fixed_font&&direct_ready(ctx)){
    /* Same label/glyph iterator and EXPAND geometry. The caller's text remains
     * live throughout this synchronous call; fallback still owns a copy. */
    d.text_local=0;lv_draw_task_t task;direct_task(&task,ctx,LV_DRAW_TASK_TYPE_LABEL,&d,&a);
    lv_draw_sw_label(&task,&d,&a);return;
  }
  lv_draw_label(layer,&d,&a);lv_draw_dispatch();
}
static uint32_t decode(const char **cursor, size_t *bytes) {
  const unsigned char *s=(const unsigned char *)*cursor;uint32_t c=*s;unsigned n=1;
  if(c>=0xc2&&c<=0xdf){c&=31;n=2;}else if(c>=0xe0&&c<=0xef){c&=15;n=3;}
  else if(c>=0xf0&&c<=0xf4){c&=7;n=4;}else if(c>=128)return 0;
  for(unsigned i=1;i<n;i++){if((s[i]&0xc0)!=0x80)return 0;c=(c<<6)|(s[i]&63);}
  if((n==2&&c<128)||(n==3&&c<2048)||(n==4&&c<65536)||c>0x10ffff||(c>=0xd800&&c<=0xdfff))return 0;
  *cursor+=n;*bytes=n;return c;
}
static bool measure(const char *value,const lv_font_t *font,ink_line_t *out,bool group) {
  memset(out,0,sizeof(*out));out->font=font;out->top=INT16_MAX;out->left=INT16_MAX;
  size_t length=strlen(value);if(length>=sizeof(out->text))return false;
  memcpy(out->text,value,length+1);
  int advance=0,units=0;unsigned count=0;const char *cursor=value;
  while(*cursor) {
    if(count==24)return false;
    size_t bytes=0;uint32_t code=decode(&cursor,&bytes);
    if(!code||code<32||code==127)return false;
    units+=code<128?1:2;if(group&&units>16)return false;
    lv_font_glyph_dsc_t glyph;
    if(!lv_font_get_glyph_dsc(font,&glyph,code,0)||glyph.is_placeholder)return false;
    count++;
    if(glyph.box_w&&glyph.box_h) {
      /* Generated fonts are uncompressed A2. Glyph boxes can contain blank
       * edge pixels; measure actual ink, not the converter's padded box. */
      const uint8_t *bitmap=lv_font_get_glyph_static_bitmap(&glyph);
      if(!bitmap||glyph.format!=LV_FONT_GLYPH_FORMAT_A2)return false;
      int left=glyph.box_w,right=-1,top=glyph.box_h,bottom=-1;
      for(int y=0;y<glyph.box_h;y++)for(int x=0;x<glyph.box_w;x++){
        unsigned bit=(unsigned)(y*glyph.box_w+x)*2u;
        if((bitmap[bit/8]>>(6-bit%8))&3u){
          if(x<left)left=x;
          if(x>right)right=x;
          if(y<top)top=y;
          if(y>bottom)bottom=y;
        }
      }
      lv_font_glyph_release_draw_data(&glyph);
      if(right>=left){
        int origin=font->line_height-font->base_line-glyph.box_h-glyph.ofs_y;
        if(origin+top<out->top)out->top=(int16_t)(origin+top);
        if(advance+glyph.ofs_x+left<out->left)out->left=(int16_t)(advance+glyph.ofs_x+left);
        if(origin+bottom+1>out->bottom)out->bottom=(int16_t)(origin+bottom+1);
        if(advance+glyph.ofs_x+right+1>out->right)out->right=(int16_t)(advance+glyph.ofs_x+right+1);
      }
    }
    advance+=glyph.adv_w;
  }
  out->advance=(int16_t)advance;
  return count&&out->top!=INT16_MAX&&out->right-out->left<=200;
}
static bool honor_layout(const char *group,uint64_t number,ink_line_t *first,ink_line_t *second) {
  if(!group||!group[0]||strlen(group)>48)return false;
  const lv_font_t *fonts[]={&ap_font_26,&ap_font_22,&ap_font_18,&ap_font_16,&ap_font_14};bool fit=false;
  for(unsigned i=0;i<5;i++)if(measure(group,fonts[i],first,true)){fit=true;break;}
  if(!fit)return false;
  char value[32];snprintf(value,sizeof(value),"No.%06" PRIu64,number);
  const lv_font_t *numbers[]={&ap_font_26,&ap_font_22,&ap_font_18,&ap_font_16,&ap_font_14};fit=false;
  for(unsigned i=0;i<5;i++)if(measure(value,numbers[i],second,false)){fit=true;break;}
  if(!fit)return false;
  int first_height=first->bottom-first->top,second_height=second->bottom-second->top;
  int top=138-(first_height+14+second_height)/2;
  first->origin_y=(int16_t)(top-first->top);second->origin_y=(int16_t)(top+first_height+14-second->top);
  first->origin_x=(int16_t)(120-(first->left+first->right)/2);
  second->origin_x=(int16_t)(120-(second->left+second->right)/2);
  return true;
}
static void honor_text(draw_context_t *layer,const ink_line_t *line) {
  /* Static gold text uses the normal label renderer once per visible line.
   * Layout retains the actual ink bounds and the existing optical centering. */
  if(!intersects_clip(layer->layer,line->origin_x+line->left-1,line->origin_y+line->top-1,
      line->origin_x+line->right,line->origin_y+line->bottom))return;
  text(layer,line->text,line->font,line->origin_x,line->origin_y,line->advance+8,0xd7ad45,false);
}
static const int16_t ornaments[30][6]={
 {28,16,212,16,2,0},{212,16,228,32,2,0},{228,32,228,244,2,0},{228,244,212,260,2,0},
 {212,260,28,260,2,0},{28,260,12,244,2,0},{12,244,12,32,2,0},{12,32,28,16,2,0},
 {30,20,54,20,3,1},{16,34,30,20,3,1},{16,34,16,56,3,1},
 {186,20,210,20,3,1},{210,20,224,34,3,1},{224,34,224,56,3,1},
 {16,220,16,242,3,1},{16,242,30,256,3,1},{30,256,54,256,3,1},
 {186,256,210,256,3,1},{210,256,224,242,3,1},{224,220,224,242,3,1},
 {12,124,19,124,1,0},{12,152,19,152,1,0},{221,124,228,124,1,0},{221,152,228,152,1,0},
 {120,24,126,30,2,1},{126,30,120,36,2,1},{120,36,114,30,2,1},{114,30,120,24,2,1},
 {96,30,108,30,1,0},{132,30,144,30,1,0}};
_Static_assert(sizeof(ornaments)<=512,"static ornaments budget");
/* Use exactly the rendered four vertices for invalidation as well. The old
 * half-extent circle invalidated many untouched pixels, especially when several
 * sprays occupied the same horizontal band. No cached geometry or extra pool. */
static bool particle_shape(const ap_confetti_particle_t *p,const lv_layer_t *layer,
    lv_point_precise_t points[4],lv_area_t *bounds,int *flip_out) {
  if(!p->life_ms)return false;
  int x=p->x/256,y=p->y/256;
  if(x<-(int)p->height||x>240+(int)p->height||y<-(int)p->height||y>278+(int)p->height)return false;
  if(layer) {
    /* Cheap off-strip rejection remains ahead of projection/task allocation. */
    /* Projected half-width <= max(1,width/2), half-height = height/2.
     * Integer sin/cos are bounded by 32767, so this still contains all four
     * vertices before the monotonic footer clamp, without caching geometry. */
    int half_width=p->width/2;if(half_width<1)half_width=1;
    int radius=half_width+p->height/2,low=y-radius,high=y+radius;
    if(low>278)low=278;
    if(high>278)high=278;
    if(!intersects_clip(layer,x-radius,low,x+radius,high))return false;
  }
  int cos=ap_confetti_sin((uint16_t)(p->angle+16384)),sin=ap_confetti_sin(p->angle);
  int flip=ap_confetti_sin((uint16_t)(p->flip+16384));int projection=flip<0?-flip:flip;if(projection<4260)projection=4260;
  int halfw=p->width*projection/65536,halfh=p->height/2;if(halfw<1)halfw=1;
  /* Opposite corners have opposite numerators. Signed division truncates toward
   * zero, so divide the four shared combinations once; do not use shifts or
   * divide each product separately. uint8 dimensions keep every sum in int32. */
  int cw=halfw*cos,sh=halfh*sin,sw=halfw*sin,ch=halfh*cos;
  int same_x=(cw-sh)/32768,cross_x=(cw+sh)/32768;
  int same_y=(sw+ch)/32768,cross_y=(sw-ch)/32768;
  points[0].x=x-same_x;points[0].y=y-same_y;
  points[1].x=x+cross_x;points[1].y=y+cross_y;
  points[2].x=x+same_x;points[2].y=y+same_y;
  points[3].x=x-cross_x;points[3].y=y-cross_y;
  for(unsigned j=0;j<4;j++){
    if(points[j].y>278)points[j].y=278; /* Content boundary, never cover footer. */
  }
  int min_x=points[0].x,max_x=points[0].x,min_y=points[0].y,max_y=points[0].y;
  for(unsigned j=1;j<4;j++){
    if(points[j].x<min_x)min_x=points[j].x;
    if(points[j].x>max_x)max_x=points[j].x;
    if(points[j].y<min_y)min_y=points[j].y;
    if(points[j].y>max_y)max_y=points[j].y;
  }
  *bounds=(lv_area_t){min_x,min_y,max_x,max_y};
  if(flip_out)*flip_out=flip;
  return !layer||intersects_clip(layer,min_x,min_y,max_x,max_y);
}
static void triangle(draw_context_t *ctx,lv_draw_triangle_dsc_t *d) {
  if(d->opa>LV_OPA_MIN&&!d->base.obj&&!d->base.drop_shadow_opa&&
      d->grad.dir==LV_GRAD_DIR_NONE&&direct_ready(ctx)){
    lv_area_t area={(int32_t)LV_MIN3(d->p[0].x,d->p[1].x,d->p[2].x),
        (int32_t)LV_MIN3(d->p[0].y,d->p[1].y,d->p[2].y),
        (int32_t)LV_MAX3(d->p[0].x,d->p[1].x,d->p[2].x),
        (int32_t)LV_MAX3(d->p[0].y,d->p[1].y,d->p[2].y)};
    lv_draw_task_t task;direct_task(&task,ctx,LV_DRAW_TASK_TYPE_TRIANGLE,d,&area);
    lv_draw_sw_triangle(&task,d);return;
  }
  lv_draw_triangle(ctx->layer,d);lv_draw_dispatch();
}
static void particles(draw_context_t *layer) {
  static const uint32_t colors[]={0xffd166,0xff796f,0x62d6b0,0x66b6ff,0xbf89ed};
  for(unsigned i=0;i<AP_CONFETTI_CAPACITY;i++){
    const ap_confetti_particle_t *p=&confetti.particles[i];
    lv_point_precise_t points[4];lv_area_t bounds;int flip;
    if(!particle_shape(p,layer->layer,points,&bounds,&flip))continue;
    lv_draw_triangle_dsc_t d;lv_draw_triangle_dsc_init(&d);d.color=lv_color_hex(colors[p->color]);
    unsigned left=p->life_ms-p->age_ms;d.opa=(lv_opa_t)((left<500?left*255/500:255)*(flip<0?7:10)/10);
    d.p[0]=points[0];d.p[1]=points[1];d.p[2]=points[2];triangle(layer,&d);
    d.p[1]=points[2];d.p[2]=points[3];triangle(layer,&d);
  }
}
static void header(draw_context_t *layer) {
  if(!intersects_clip(layer->layer,0,12,239,12+ap_font_16.line_height-1))return;
  const int side=16;
  const char *clock=model.clock_known?model.clock:"请同步校时";
  /* Fixed-font ink: title at x16 starts at x17. Clock 0/1 have a 1px
   * left bearing; 2 and the unknown-time prompt have none. */
  int clock_x=side+((clock[0]=='0'||clock[0]=='1')?0:1);
  text(layer,clock,&ap_font_16,clock_x,12,125,model.clock_known?GRAY:RED,false);
  char b[12];if(model.battery_percent<0)snprintf(b,sizeof(b),"--%%");else snprintf(b,sizeof(b),"%d%%",model.battery_percent);
  lv_point_t size;lv_text_get_size(&size,b,&ap_font_16,0,0,52,LV_TEXT_FLAG_EXPAND);
  /* The final '%' has 1px trailing bearing: visible right margin is 17px,
   * matching the title/clock ink, for every battery string width. */
  text(layer,b,&ap_font_16,240-side-size.x,12,size.x,model.battery_percent>=0&&model.battery_percent<=15?RED:GREEN,false);
}
static void footer(draw_context_t *layer,const char *s) { text(layer,s,&ap_font_15,8,293,224,GRAY,true); }
enum {
  MINIAPP_QR_SCALE=3, MINIAPP_QR_QUIET=4,
  MINIAPP_QR_SIZE=(AP_MINIAPP_QR_MODULES+2*MINIAPP_QR_QUIET)*MINIAPP_QR_SCALE,
  MINIAPP_QR_X=(240-MINIAPP_QR_SIZE)/2, MINIAPP_QR_Y=133,
};
_Static_assert(sizeof(ap_miniapp_qr)==246,"fixed QR flash budget");
_Static_assert(MINIAPP_QR_SIZE<=240&&MINIAPP_QR_Y+MINIAPP_QR_SIZE<=293,"QR fits before footer");
static bool miniapp_qr_dark(const uint8_t *row,int x) {
  return (row[x/8]&(0x80u>>(x%8)))!=0;
}
static void miniapp_qr(draw_context_t *ctx) {
  const lv_area_t *clip=&ctx->layer->_clip_area;
  if(!intersects_clip(ctx->layer,MINIAPP_QR_X,MINIAPP_QR_Y,
                      MINIAPP_QR_X+MINIAPP_QR_SIZE-1,MINIAPP_QR_Y+MINIAPP_QR_SIZE-1))return;
  /* Keep normal QR polarity and an unbroken quiet zone, but only inside
   * this symbol. Draw onto the existing partial strip, no image or canvas. */
  rect(ctx,MINIAPP_QR_X,MINIAPP_QR_Y,MINIAPP_QR_SIZE,MINIAPP_QR_SIZE,WHITE);
  const int x=MINIAPP_QR_X+MINIAPP_QR_QUIET*MINIAPP_QR_SCALE;
  const int y=MINIAPP_QR_Y+MINIAPP_QR_QUIET*MINIAPP_QR_SCALE;
  for(int r=0;r<AP_MINIAPP_QR_MODULES;r++){
    int top=y+r*MINIAPP_QR_SCALE;
    if(top>clip->y2)break;
    if(top+MINIAPP_QR_SCALE-1<clip->y1)continue;
    const uint8_t *row=ap_miniapp_qr[r];
    for(int col=0;col<AP_MINIAPP_QR_MODULES;){
      if(!miniapp_qr_dark(row,col)){col++;continue;}
      int start=col++;
      while(col<AP_MINIAPP_QR_MODULES&&miniapp_qr_dark(row,col))col++;
      rect(ctx,x+start*MINIAPP_QR_SCALE,top,(col-start)*MINIAPP_QR_SCALE,MINIAPP_QR_SCALE,BG);
    }
  }
}
static void notice(draw_context_t *layer) {
  const char *a=NULL,*b=NULL;uint32_t color=RED;char saved[40];
  switch(model.notice){
  case AP_NOTICE_TIME:a="时间未校准";b="请先同步手机";break;
  case AP_NOTICE_FULL:a="存储已满";b="请先同步";break;
  case AP_NOTICE_STORAGE:a="存储不可用";b="请先同步手机";break;
  case AP_NOTICE_BUSY:a="正在准备";b="请稍候";break;
  case AP_NOTICE_SAVED:snprintf(saved,sizeof(saved),"已保存 第 %u 条",model.saved_ordinal);a=saved;color=GREEN;break;
  case AP_NOTICE_SHORT:a="太短，未保存";color=AMBER;break;
  case AP_NOTICE_ERROR:a="处理失败";b="请重试";break;
  case AP_NOTICE_LIMIT:a="已录满";b="已保存，请松开";color=GREEN;break;
  case AP_NOTICE_BATTERY:a="电量过低";b="请充电";break;
  case AP_NOTICE_SYNC:a="同步中";b="暂不能录音";break;
  case AP_NOTICE_SYNC_DONE:snprintf(saved,sizeof(saved),"已同步 %u 条",model.sync_done);a=saved;color=GREEN;break;
  case AP_NOTICE_SYNC_LOST:a="同步中断";snprintf(saved,sizeof(saved),"已同步 %u 条",model.sync_done);b=saved;color=AMBER;break;
  case AP_NOTICE_UPDATE_READY:a="固件已准备";color=GREEN;break;
  case AP_NOTICE_UPDATE_LOST:a="固件准备中断";color=AMBER;break;
  default:return;
  }
  rect(layer,8,112,224,b?80:48,color);text(layer,a,&ap_font_20,12,121,216,BG,true);
  if(b)text(layer,b,&ap_font_16,12,156,216,BG,true);
}
typedef struct { unsigned index; int y; const char *previous; } list_cursor_t;
typedef struct { const ap_ui_row_t *row; int heading_y,y; bool heading; } list_slot_t;
static bool list_next(const ap_ui_model_t *view,list_cursor_t *cursor,list_slot_t *slot) {
  if(cursor->index>=view->row_count||cursor->index>=AP_UI_ROWS)return false;
  const ap_ui_row_t *row=&view->rows[cursor->index];
  bool heading=strcmp(cursor->previous,row->date)!=0;
  int bottom=view->count>=view->capacity||view->capacity-view->count<=10?270:274;
  /* Fit the painted 42px row; its trailing 2px gap need not fit. Reserve the
   * separate y270 storage warning when capacity is low or exhausted. */
  if(cursor->y+(heading?22:0)+42>bottom)return false;
  *slot=(list_slot_t){.row=row,.heading_y=cursor->y,.heading=heading};
  if(heading){cursor->y+=22;cursor->previous=row->date;}
  slot->y=cursor->y;cursor->y+=44;cursor->index++;return true;
}
static void draw_content(lv_event_t *event) {
  draw_context_t ctx=draw_context(event);draw_context_t *layer=&ctx;
  rect(layer,0,0,240,320,model.asleep?0:model.recording?0x220c0f:model.syncing?0x0a1828:BG);
  if(model.asleep)return;
  char value[80];
  if(model.page==AP_PAGE_AUTH){text(layer,"恢复云端数据",&ap_font_20,10,114,220,WHITE,true);footer(layer,"确定 允许 · ▲ 取消");return;}
  if(model.syncing){
    if(model.receiving_update){
      text(layer,"正在准备固件",&ap_font_20,10,103,220,BLUE,true);
    }else{
      text(layer,"正在同步",&ap_font_20,10,84,220,BLUE,true);
      snprintf(value,sizeof(value),"%u / %u 条",model.sync_done,model.sync_total);
      text(layer,value,&ap_font_20,10,130,220,WHITE,true);
      rect(layer,25,180,190,7,0x1c3452);
      if(model.sync_total)rect(layer,25,180,190*model.sync_done/model.sync_total,7,BLUE);
    }
    text(layer,"请把手机放在附近",&ap_font_16,10,225,220,GRAY,true);
    notice(layer);return;
  }
  if(model.recording){uint64_t now=now_ms();header(layer);unsigned seconds=model.record_samples/16000;if(seconds>30)seconds=30;
    if((now/500)%2==0)rect(layer,110,67,20,20,RED);
    snprintf(value,sizeof(value),"%02u / 30",seconds);text(layer,value,&ap_font_48,8,106,224,WHITE,true);text(layer,"秒",&ap_font_16,105,171,30,GRAY,true);
    rect(layer,20,207,200,8,0x51252a);rect(layer,20,207,200*(int)seconds/30,8,seconds>=25?AMBER:RED);
    if(model.saving)text(layer,"正在保存",&ap_font_20,8,242,224,GRAY,true);
    else if(seconds>=25){snprintf(value,sizeof(value),"还剩 %u 秒",30-seconds);text(layer,value,&ap_font_20,8,242,224,AMBER,true);}
    footer(layer,"松开保存");return;}
  if(model.page==AP_PAGE_STATUS){text(layer,"设备状态",&ap_font_20,16,16,208,BLUE,true);
    snprintf(value,sizeof(value),"存储 %u/%u",model.count,model.capacity);text(layer,value,&ap_font_16,20,54,200,GRAY,false);
    if(model.corrupt){snprintf(value,sizeof(value),"异常 %u 条",model.corrupt);text(layer,value,&ap_font_16,140,54,90,AMBER,false);}
    snprintf(value,sizeof(value),"ID %s",model.card_id);text(layer,value,&ap_font_16,20,82,212,WHITE,false);
    snprintf(value,sizeof(value),"版本 %s",model.firmware);text(layer,value,&ap_font_16,20,108,210,GRAY,false);
    miniapp_qr(layer);footer(layer,"确定 返回");notice(layer);return;}
  if(model.page==AP_PAGE_HONOR){for(unsigned i=0;i<30;i++)line(layer,ornaments[i][0],ornaments[i][1],ornaments[i][2],ornaments[i][3],ornaments[i][4],ornaments[i][5]?0xb28c43:0x745b31);
    if(honor.valid){honor_text(layer,&honor.group);honor_text(layer,&honor.number);}else{text(layer,"荣誉待领取",&ap_font_22,20,107,200,0xd7ad45,true);text(layer,"请同步手机",&ap_font_18,20,151,200,GRAY,true);}
    particles(layer);footer(layer,"▲ 上喷 · ▼ 下喷 · 确定 返回");notice(layer);return;}
  header(layer);snprintf(value,sizeof(value),"待同步 %u 条",model.count);text(layer,value,&ap_font_20,16,44,208,BLUE,false);
  if(!model.storage_ready)text(layer,"需要受控初始化",&ap_font_16,12,109,216,AMBER,true);
  else if(!model.count){text(layer,"暂无录音",&ap_font_20,10,125,220,GRAY,true);text(layer,model.clock_known?"按住确定开始录音":"同步手机后才能录音",&ap_font_16,5,170,230,MUTED,true);}
  list_cursor_t cursor={.y=78,.previous=""};list_slot_t slot;
  while(list_next(&model,&cursor,&slot)){
    const ap_ui_row_t *r=slot.row;int y=slot.y;
    if(slot.heading){text(layer,r->date,&ap_font_14,18,slot.heading_y,204,r->today?BLUE:MUTED,false);line(layer,146,slot.heading_y+13,221,slot.heading_y+13,1,0x28323f);}
    if(r->selected){rect(layer,10,y,220,42,0x1c3452);rect(layer,10,y,3,42,model.playing?GREEN:BLUE);
      if(model.playing&&model.playback_total_samples)rect(layer,13,y,217*(int64_t)model.playback_samples/model.playback_total_samples,42,0x154936);}
    snprintf(value,sizeof(value),r->selected&&model.playing?"▶":"%02u",r->ordinal);text(layer,value,&ap_font_16,19,y+10,30,r->selected?BLUE:MUTED,false);
    text(layer,r->time,&ap_font_22,60,y+6,89,WHITE,false);
    if(r->selected&&model.playing)snprintf(value,sizeof(value),"%u/%u\"",(unsigned)(model.playback_samples/16000),r->duration_sec);else snprintf(value,sizeof(value),"%u\"",r->duration_sec);
    text(layer,value,&ap_font_16,158,y+11,64,r->selected&&model.playing?GREEN:GRAY,false);
  }
  if(model.count>=model.capacity)text(layer,"存储已满，请同步",&ap_font_16,8,270,224,AMBER,true);
  else if(model.capacity-model.count<=10){snprintf(value,sizeof(value),"剩余 %u 条空间",model.capacity-model.count);text(layer,value,&ap_font_16,8,270,224,AMBER,true);}
  footer(layer,model.playing?"确定 停止 · ▲▼ 选择":!model.clock_known?"请打开小程序同步校时":"确定 播放 · 按住 录音");notice(layer);
}
static void draw(lv_event_t *event) {
  lv_event_code_t code=lv_event_get_code(event);
  if(code==LV_EVENT_COVER_CHECK) {
    const lv_area_t *area=lv_event_get_cover_area(event);
    /* The same original opaque-canvas proof; direct rendering does not change
     * COVER_CHECK ordering or permission to skip the parent background. */
    if(area&&area->x1>=0&&area->y1>=0&&area->x2<=239&&area->y2<=319&&canvas_plain()) {
      lv_event_set_cover_res(event,LV_COVER_RES_COVER);lv_event_stop_processing(event);
    }
    return;
  }
  if(code!=LV_EVENT_DRAW_MAIN)return;
  dirty_pending=false; /* Timer and rendering share the LVGL lock/task. */
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
  uint64_t started=bsp_display_perf_draw_begin();
#endif
  draw_content(event);
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
  bsp_display_perf_draw_end(started);
#endif
}
static void dirty_add(dirty_band_t bands[DIRTY_BANDS],int x1,int y1,int x2,int y2) {
  if(x1<0)x1=0;
  if(y1<0)y1=0;
  if(x2>239)x2=239;
  if(y2>319)y2=319;
  if(x1>x2||y1>y2)return;
  for(unsigned i=(unsigned)y1/DIRTY_BAND_HEIGHT;i<=(unsigned)y2/DIRTY_BAND_HEIGHT;i++) {
    dirty_band_t *b=&bands[i];int top=(int)i*DIRTY_BAND_HEIGHT,bottom=top+DIRTY_BAND_HEIGHT-1;
    if(top<y1)top=y1;
    if(bottom>y2)bottom=y2;
    if(x1<b->x1)b->x1=(int16_t)x1;
    if(x2>b->x2)b->x2=(int16_t)x2;
    if(top<b->y1)b->y1=(int16_t)top;
    if(bottom>b->y2)b->y2=(int16_t)bottom;
  }
}
static void dirty_particles(dirty_band_t bands[DIRTY_BANDS]) {
  for(unsigned i=0;i<AP_CONFETTI_CAPACITY;i++) {
    lv_point_precise_t points[4];lv_area_t bounds;
    if(!particle_shape(&confetti.particles[i],NULL,points,&bounds,NULL))continue;
    /* Locked integer LVGL triangle rasterization clips to the exact vertex
     * bounds. Include both old/new poses; expired/replaced pixels still clear. */
    dirty_add(bands,bounds.x1,bounds.y1,bounds.x2,bounds.y2);
  }
}
static bool claim_burst(int *burst) {
  int pending=atomic_load(&pending_burst);
  if(pending&BURST_RESET)return false;
  /* The only writer allowed outside this LVGL lock is coordinator cancel.
   * A failed claim retains its RESET; a cancel after a successful claim marks
   * the next entry while this already-started old frame may finish. */
  if(!atomic_compare_exchange_strong(&pending_burst,&pending,0))return false;
  *burst=pending&BURST_DIRECTION_MASK;return true;
}
static void frame(lv_timer_t *unused) {
  (void)unused;int64_t start=esp_timer_get_time();if(!confetti.active)return;
  int burst=0;if(!claim_burst(&burst))return;
  dirty_band_t bands[DIRTY_BANDS];
  bool full=dirty_pending;
  if(!full) {
    for(unsigned i=0;i<DIRTY_BANDS;i++)bands[i]=(dirty_band_t){240,320,-1,-1};
    dirty_particles(bands); /* Old pixels include expired/replaced particles. */
  }
  uint64_t now=now_ms();ap_confetti_step(&confetti,now);
  if(burst)ap_confetti_burst(&confetti,burst==2,now);
  if(full)lv_obj_invalidate(canvas);
  else {
    dirty_particles(bands);
    for(unsigned i=0;i<DIRTY_BANDS;i++) {
      const dirty_band_t *b=&bands[i];if(b->x1>b->x2)continue;
      lv_area_t area={b->x1,b->y1,b->x2,b->y2};
      lv_obj_invalidate_area(canvas,&area);dirty_pending=true;
    }
  }
  metrics.frames++;metrics.particles=ap_confetti_count(&confetti);
  uint32_t elapsed=(uint32_t)(esp_timer_get_time()-start);if(elapsed>metrics.max_update_us)metrics.max_update_us=elapsed;
}
esp_err_t ap_ui_init(void) {
  if(canvas)return ESP_ERR_INVALID_STATE;
  if(!bsp_lvgl_lock(100))return ESP_ERR_TIMEOUT;
  canvas=lv_obj_create(lv_screen_active());if(!canvas){bsp_lvgl_unlock();return ESP_ERR_NO_MEM;}
  lv_obj_remove_style_all(canvas);lv_obj_set_size(canvas,240,320);lv_obj_set_pos(canvas,0,0);lv_obj_remove_flag(canvas,LV_OBJ_FLAG_SCROLLABLE|LV_OBJ_FLAG_CLICKABLE);
  if(!lv_obj_add_event_cb(canvas,draw,LV_EVENT_DRAW_MAIN,NULL)||
      !lv_obj_add_event_cb(canvas,draw,LV_EVENT_COVER_CHECK|LV_EVENT_PREPROCESS,NULL)) {
    lv_obj_delete(canvas);canvas=NULL;bsp_lvgl_unlock();return ESP_ERR_NO_MEM;
  }
#if defined(AP_VALIDATION_BUILD) && AP_VALIDATION_BUILD == 1
  if(!bsp_display_perf_watch(canvas)){lv_obj_delete(canvas);canvas=NULL;bsp_lvgl_unlock();return ESP_ERR_NO_MEM;}
#endif
  timer=lv_timer_create(frame,50,NULL);
  if(!timer){lv_obj_delete(canvas);canvas=NULL;bsp_lvgl_unlock();return ESP_ERR_NO_MEM;}
  lv_timer_pause(timer);metrics.animation_bytes=sizeof(confetti)+sizeof(honor)+sizeof(metrics)+sizeof(dirty_pending);bsp_lvgl_unlock();return ESP_OK;
}
static bool list_base_paint_same(const ap_ui_model_t *next) {
  if(model.page!=AP_PAGE_LIST||next->page!=AP_PAGE_LIST||model.asleep||next->asleep||
      model.recording||next->recording||model.syncing||next->syncing||model.playing||next->playing||
      model.notice!=AP_NOTICE_NONE||next->notice!=AP_NOTICE_NONE)return false;
  /* Only fields painted by the ordinary list belong here. Accepting hidden
   * audio/status fields still updates model; it must not erase prior damage. */
  return model.clock_known==next->clock_known&&model.storage_ready==next->storage_ready&&
      model.battery_percent==next->battery_percent&&model.count==next->count&&
      model.capacity==next->capacity&&(!model.clock_known||!strcmp(model.clock,next->clock));
}
static bool list_date_valid(const char *date) {
  if(strlen(date)!=17||date[0]<'0'||date[0]>'1'||date[1]<'0'||date[1]>'9'||date[2]!='/'||
      date[3]<'0'||date[3]>'3'||date[4]<'0'||date[4]>'9'||
      memcmp(date+5,"（周",6)||memcmp(date+14,"）",3))return false;
  unsigned month=(unsigned)(date[0]-'0')*10u+(unsigned)(date[1]-'0');
  unsigned day=(unsigned)(date[3]-'0')*10u+(unsigned)(date[4]-'0');
  static const unsigned char days[]={31,29,31,30,31,30,31,31,30,31,30,31};
  if(month<1||month>12||day<1||day>days[month-1])return false;
  const char *week="日一二三四五六";
  for(unsigned i=0;i<7;i++)if(!memcmp(date+11,week+i*3,3))return true;
  return false;
}
static bool list_time_valid(const char *time) {
  if(strlen(time)!=5||time[0]<'0'||time[0]>'2'||time[1]<'0'||time[1]>'9'||
      time[2]!=':'||time[3]<'0'||time[3]>'5'||time[4]<'0'||time[4]>'9')return false;
  return time[0]!='2'||time[1]<='3';
}
/* EXPAND is not a width clip. Prove every real glyph box fits the original
 * field before using that field as a conservative invalidation rectangle.
 * Descriptor queries only: no bitmap scan, decoded glyph or persistent cache. */
static bool list_text_fits(const char *value,const lv_font_t *font,int width) {
  int advance=0;const char *p=value;
  while(*p){
    size_t bytes;uint32_t code=decode(&p,&bytes);if(!code)return false;
    const char *next=p;uint32_t following=*next?decode(&next,&bytes):0;
    lv_font_glyph_dsc_t g;
    if(!lv_font_get_glyph_dsc(font,&g,code,following)||g.is_placeholder||g.format!=LV_FONT_GLYPH_FORMAT_A2)return false;
    if(g.box_w&&g.box_h){
      int x=advance+g.ofs_x,y=font->line_height-font->base_line-g.box_h-g.ofs_y;
      if(x<0||x+g.box_w>width||y<0||y+g.box_h>font->line_height)return false;
    }
    advance+=g.adv_w;
  }
  return true;
}
static bool list_fields_valid(const ap_ui_model_t *view) {
  list_cursor_t cursor={.y=78,.previous=""};list_slot_t slot;char value[12];
  while(list_next(view,&cursor,&slot)){
    const ap_ui_row_t *r=slot.row;
    if(!list_date_valid(r->date)||!list_time_valid(r->time)||r->ordinal<1||r->ordinal>80||r->duration_sec>30)return false;
    if(slot.heading&&!list_text_fits(r->date,&ap_font_14,204))return false;
    if(!list_text_fits(r->time,&ap_font_22,89))return false;
    snprintf(value,sizeof(value),"%02u",r->ordinal);if(!list_text_fits(value,&ap_font_16,30))return false;
    snprintf(value,sizeof(value),"%u\"",r->duration_sec);if(!list_text_fits(value,&ap_font_16,64))return false;
  }
  return true;
}
static void list_damage(int x,int y,int width,int height) {
  lv_area_t area={x,y,x+width-1,y+height-1};lv_obj_invalidate_area(canvas,&area);
}
/* Called only after both views pass the fixed-font ink/format proof. The
 * selected background is 42px tall; ordinary rows paint only these labels.
 * Include old and new extents separately so erased/disappearing tails clear. */
static void list_suffix_bounds(const list_slot_t *slot,int *top,int *bottom) {
  int first=slot->heading?slot->heading_y:slot->y;
  int last=slot->y+11+ap_font_16.line_height-1;
  int time_last=slot->y+6+ap_font_22.line_height-1;
  if(time_last>last)last=time_last;
  if(slot->row->selected&&slot->y+41>last)last=slot->y+41;
  if(slot->heading){
    int heading_last=slot->heading_y+ap_font_14.line_height-1;
    if(heading_last<slot->heading_y+14)heading_last=slot->heading_y+14;
    if(heading_last>last)last=heading_last;
  }
  if(first<*top)*top=first;
  if(last>*bottom)*bottom=last;
}
static bool list_damage_changed(const ap_ui_model_t *next) {
  if(!list_base_paint_same(next)||!list_fields_valid(&model)||!list_fields_valid(next))return false;
  list_cursor_t old_cursor={.y=78,.previous=""},new_cursor=old_cursor;
  list_slot_t old_slot,new_slot;unsigned common=0;bool suffix=false;
  int suffix_top=320,suffix_bottom=-1;
  /* Validate the whole visible layout before submitting any damage. Keep the
   * shared geometry prefix, then include every old/new visible suffix slot;
   * a later date regrouping can expose a row with unchanged row_count. */
  for(;;){
    bool old_visible=list_next(&model,&old_cursor,&old_slot);
    bool new_visible=list_next(next,&new_cursor,&new_slot);
    if(!old_visible&&!new_visible)break;
    if(old_visible!=new_visible||(old_visible&&(old_slot.y!=new_slot.y||old_slot.heading!=new_slot.heading)))suffix=true;
    if(suffix){
      if(old_visible)list_suffix_bounds(&old_slot,&suffix_top,&suffix_bottom);
      if(new_visible)list_suffix_bounds(&new_slot,&suffix_top,&suffix_bottom);
    }else common++;
  }
  old_cursor=(list_cursor_t){.y=78,.previous=""};new_cursor=old_cursor;
  for(unsigned i=0;i<common&&list_next(&model,&old_cursor,&old_slot)&&list_next(next,&new_cursor,&new_slot);i++){
    const ap_ui_row_t *before=old_slot.row,*after=new_slot.row;int y=new_slot.y;
    if(new_slot.heading&&(strcmp(before->date,after->date)||before->today!=after->today))
      list_damage(0,new_slot.heading_y,240,22);
    if(before->selected!=after->selected)list_damage(10,y,220,42);
    else{
      if(before->ordinal!=after->ordinal)list_damage(19,y+10,30,ap_font_16.line_height);
      if(strcmp(before->time,after->time))list_damage(60,y+6,89,ap_font_22.line_height);
      if(before->duration_sec!=after->duration_sec)list_damage(158,y+11,64,ap_font_16.line_height);
    }
  }
  if(suffix)list_damage(0,suffix_top,240,suffix_bottom-suffix_top+1);
  return true;
}
bool ap_ui_present(const ap_ui_model_t *next) {
  if(!canvas||!next||!bsp_lvgl_present_lock())return false;
  bool animate=next->page==AP_PAGE_HONOR&&!next->asleep&&next->animation_allowed&&!next->recording&&!next->syncing;
  bool reset=animate&&(atomic_load(&pending_burst)&BURST_RESET);
  if(animate&&(!confetti.active||reset)){
    entered_ms=now_ms();ap_confetti_start(&confetti,entered_ms,(uint32_t)entered_ms);
    /* Coordinator cannot cancel concurrently with its own present; other UI
     * producers hold this same lock. Preserve this entry's later direction. */
    atomic_fetch_and(&pending_burst,BURST_DIRECTION_MASK);
    lv_timer_set_period(lv_display_get_refr_timer(lv_display_get_default()),50);lv_timer_resume(timer);
  }else if(!animate){
    atomic_store(&pending_burst,0);
    if(confetti.active){lv_timer_pause(timer);ap_confetti_stop(&confetti);lv_timer_set_period(lv_display_get_refr_timer(lv_display_get_default()),100);}
  }
  bool changed=memcmp(&model,next,sizeof(model))!=0;
  bool list_damage=changed&&list_damage_changed(next);model=*next;
  if(reset||(changed&&!list_damage))lv_obj_invalidate(canvas);
  bsp_lvgl_unlock();
  return true;
}
void ap_ui_burst(bool downward){
  if(!canvas||!bsp_lvgl_lock(100))return;
  int pending=atomic_load(&pending_burst);
  /* The business page may have entered honor while its first present is busy.
   * Keep its latest direction until accepted, even though UI is not active yet. */
  atomic_store(&pending_burst,(pending&BURST_RESET)|(downward?2:1));
  if(confetti.active&&!(pending&BURST_RESET))confetti.auto_ms=now_ms();
  bsp_lvgl_unlock();
}
void ap_ui_cancel_burst(void){atomic_store(&pending_burst,BURST_RESET);}
bool ap_ui_set_honor(const char *group,uint64_t number) {
  if(!canvas||!bsp_lvgl_lock(100))return false;
  ink_line_t first,second;
  bool accepted=honor_layout(group,number,&first,&second);
  if(accepted){honor.group=first;honor.number=second;honor.valid=true;lv_obj_invalidate(canvas);}
  bsp_lvgl_unlock();return accepted;
}
ap_ui_metrics_t ap_ui_metrics(void){ap_ui_metrics_t out={0};if(!canvas||!bsp_lvgl_lock(100))return out;out=metrics;bsp_lvgl_unlock();return out;}

void ap_ui_quiesce(void) {
  if(!canvas||!bsp_lvgl_lock(100))return;
  lv_timer_pause(timer);atomic_store(&pending_burst,0);ap_confetti_stop(&confetti);
  lv_timer_set_period(lv_display_get_refr_timer(lv_display_get_default()),100);
  bsp_lvgl_unlock();
}

bool ap_ui_validate_honor(const char *group,uint64_t number) {
  if(!bsp_lvgl_lock(100))return false;
  ink_line_t first,second;bool valid=honor_layout(group,number,&first,&second);
  bsp_lvgl_unlock();return valid;
}
