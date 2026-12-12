#include "app_ui_internal.h"
#include "app_telemetry.h"
#include "app_gyro_calibration.h"
#include "app_ui_modal.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define G 9.80665f
#define RAD 0.01745329252f
extern const lv_font_t font_16,font_24;
static uint16_t framebuffer[480*480],draw_buffer[480*40];
static int64_t now_us=1000000;
static app_telemetry_snapshot_t sample;
static uint32_t interest;
static unsigned interest_updates,telemetry_reads,dirty_calls;
static unsigned calibration_cancels;
static const char *output;
static app_gyro_calibration_status_t calibration;
esp_err_t app_telemetry_gyro_calibration_begin(void)
{
    calibration = (app_gyro_calibration_status_t){
        .phase = APP_GYRO_CAL_COUNTDOWN, .remaining_ms = 2000,
    };
    return ESP_OK;
}
esp_err_t app_telemetry_gyro_calibration_cancel(void)
{
    if (calibration.phase != APP_GYRO_CAL_COUNTDOWN && calibration.phase != APP_GYRO_CAL_SAMPLING)
        return ESP_ERR_INVALID_STATE;
    calibration.phase = APP_GYRO_CAL_CANCELLED;
    ++calibration_cancels;
    return ESP_OK;
}
void app_telemetry_gyro_calibration_get(app_gyro_calibration_status_t *out) { *out = calibration; }
esp_err_t app_usb_input_modal_open(lv_obj_t *box, lv_obj_t *preferred)
{ assert(box && preferred); return ESP_OK; }

int64_t esp_timer_get_time(void) {return now_us;}
const char *esp_err_to_name(esp_err_t e) {return e==ESP_OK?"ESP_OK":e==ESP_ERR_TIMEOUT?"ESP_ERR_TIMEOUT":"ESP_ERR_NOT_FOUND";}
bool app_power_is_sleeping(const app_power_t *p) {return p&&p->sleeping;}
void app_telemetry_get(app_telemetry_snapshot_t *s) {++telemetry_reads;*s=sample;}
void app_telemetry_set_interest(uint32_t mask) {interest=mask;++interest_updates;}
const lv_font_t *app_ui_chinese_font_size(unsigned px)
{
    static lv_font_t small,large;
    static bool initialized;
    if(!initialized){small=font_16;large=font_24;small.fallback=&lv_font_montserrat_16;large.fallback=&lv_font_montserrat_24;initialized=true;}
    return px>=24?&large:&small;
}
const lv_font_t *app_ui_chinese_font(void) {return app_ui_chinese_font_size(16);}
lv_obj_t *app_ui_add_text(lv_obj_t *p,const char *s,lv_align_t a,int32_t x,int32_t y,uint32_t c,const lv_font_t *f)
{
    lv_obj_t *o=lv_label_create(p);lv_label_set_text(o,s);
    lv_obj_set_style_text_font(o,f?f:app_ui_chinese_font(),0);
    lv_obj_set_style_text_color(o,lv_color_hex(c),0);lv_obj_align(o,a,x,y);return o;
}
void app_ui_label_text(lv_obj_t *o,const char *s)
{if(strcmp(lv_label_get_text(o),s))lv_label_set_text(o,s);}
void app_ui_label_fmt(lv_obj_t *o,const char *fmt,...)
{char s[512];va_list a;va_start(a,fmt);vsnprintf(s,sizeof(s),fmt,a);va_end(a);app_ui_label_text(o,s);}
lv_obj_t *app_ui_begin_page(app_ui_t *ui,const char *title)
{
    app_telemetry_set_interest(0); /* Same page-common subscription ownership. */
    if(ui->timer){lv_timer_delete(ui->timer);ui->timer=NULL;}
    if(ui->page_cleanup){void(*cleanup)(app_ui_t*)=ui->page_cleanup;ui->page_cleanup=NULL;cleanup(ui);}
    assert(!ui->page_context);
    ui->page_back = NULL;
    ui->page_suspend = NULL;
    lv_obj_t *old=ui->screen;
    ui->screen=lv_obj_create(NULL);lv_obj_remove_flag(ui->screen,LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(ui->screen,lv_color_hex(0x070A12),0);
    lv_obj_set_style_bg_opa(ui->screen,LV_OPA_COVER,0);
    lv_obj_set_style_text_font(ui->screen,app_ui_chinese_font(),0);
    lv_obj_t *back=lv_button_create(ui->screen);lv_obj_set_pos(back,14,12);lv_obj_set_size(back,72,44);
    lv_obj_set_style_radius(back,18,0);lv_obj_set_style_bg_color(back,lv_color_hex(0x18243A),0);
    app_ui_add_text(back,"<",LV_ALIGN_CENTER,0,0,0xBFD7FF,app_ui_chinese_font());
    app_ui_add_text(ui->screen,title,LV_ALIGN_TOP_MID,0,20,0xEAF2FF,app_ui_chinese_font_size(24));
    ui->content=lv_obj_create(ui->screen);lv_obj_set_size(ui->content,448,394);
    lv_obj_align(ui->content,LV_ALIGN_BOTTOM_MID,0,-14);lv_obj_set_style_radius(ui->content,24,0);
    lv_obj_set_style_bg_color(ui->content,lv_color_hex(0x10192A),0);
    lv_obj_set_style_border_width(ui->content,0,0);lv_obj_set_style_pad_all(ui->content,20,0);
    lv_screen_load(ui->screen);if(old)lv_obj_delete(old);return ui->content;
}
void app_ui_set_timer(app_ui_t *ui,lv_timer_cb_t cb,uint32_t period)
{assert(!ui->timer);ui->timer=lv_timer_create(cb,period,ui);assert(ui->timer);}
static void flush(lv_display_t *d,const lv_area_t *a,uint8_t *bytes)
{
    const uint16_t *p=(const uint16_t*)bytes;
    for(int y=a->y1;y<=a->y2;++y)for(int x=a->x1;x<=a->x2;++x){assert(x>=0&&x<480&&y>=0&&y<480);framebuffer[y*480+x]=*p++;}
    lv_display_flush_ready(d);
}
static void advance(unsigned ms)
{for(unsigned i=0;i<ms;++i){++dirty_calls;now_us+=1000;lv_tick_inc(1);lv_timer_handler();}}
static void input(float ax,float ay,float az,float gx,float gy,float gz)
{sample=(app_telemetry_snapshot_t){.imu={.accel_mps2={ax,ay,az},.gyro_dps={gx,gy,gz},.gyro_bias_valid=true},.imu_updated_ms=(uint32_t)(now_us/1000)};}
static void feed(float ax,float ay,float az,float gx,float gy,float gz,unsigned count)
{for(unsigned i=0;i<count;++i){input(ax,ay,az,gx,gy,gz);advance(20);}lv_refr_now(NULL);}
static void pose(float roll,float pitch,unsigned count)
{feed(-sinf(pitch*RAD)*G,sinf(roll*RAD)*cosf(pitch*RAD)*G,cosf(roll*RAD)*cosf(pitch*RAD)*G,0,0,0,count);}
static lv_obj_t *find(lv_obj_t *p,const char *s)
{
    if(lv_obj_check_type(p,&lv_label_class)&&!strcmp(lv_label_get_text(p),s))return p;
    for(unsigned i=0;i<lv_obj_get_child_count(p);++i){lv_obj_t *o=find(lv_obj_get_child(p,(int32_t)i),s);if(o)return o;}return NULL;
}
static lv_obj_t *model(app_ui_t *ui)
{
    lv_obj_t *caption = find(ui->screen, "动态加速度");
    assert(caption);
    lv_obj_t *overview = lv_obj_get_parent(caption);
    for (size_t i = 0; i < lv_obj_get_child_count(overview); ++i) {
        lv_obj_t *view = lv_obj_get_child(overview, (int32_t)i);
        if (lv_obj_get_width(view) == 252 && lv_obj_get_height(view) == 166) return view;
    }
    assert(!"model missing"); return NULL;
}
static float value(app_ui_t *ui,unsigned index)
{
    static const char *const captions[] = {"横滚", "俯仰", "相对航向"};
    lv_obj_t *caption = find(ui->screen, captions[index]);
    assert(caption);
    lv_obj_t *reading = lv_obj_get_child(lv_obj_get_parent(caption), 1);
    assert(reading && lv_obj_check_type(reading, &lv_label_class));
    return strtof(lv_label_get_text(reading), NULL);
}
static uint32_t model_hash(app_ui_t *ui)
{
    lv_refr_now(NULL);lv_obj_update_layout(ui->screen);lv_area_t a;lv_obj_get_coords(model(ui),&a);
    uint32_t h=2166136261U;
    for(int y=a.y1+8;y<=a.y2-8;++y)for(int x=a.x1+8;x<=a.x2-8;++x)h=(h^framebuffer[y*480+x])*16777619U;
    return h;
}
static uint32_t next_codepoint(const char **s)
{
    const unsigned char *p=(const unsigned char*)*s;uint32_t c=*p++;
    if(c>=0xf0){c=(c&7)<<18;c|=(uint32_t)(*p++&63)<<12;c|=(uint32_t)(*p++&63)<<6;c|=*p++&63;}
    else if(c>=0xe0){c=(c&15)<<12;c|=(uint32_t)(*p++&63)<<6;c|=*p++&63;}
    else if(c>=0xc0){c=(c&31)<<6;c|=*p++&63;}
    *s=(const char*)p;return c;
}
static void check_labels(lv_obj_t *p)
{
    if(lv_obj_check_type(p,&lv_label_class)){
        lv_area_t a;lv_obj_get_coords(p,&a);
        if(a.x1<0||a.y1<0||a.x2>=480||a.y2>=480)fprintf(stderr,"out of bounds %s (%d,%d)-(%d,%d)\n",lv_label_get_text(p),(int)a.x1,(int)a.y1,(int)a.x2,(int)a.y2);
        assert(a.x1>=0&&a.y1>=0&&a.x2<480&&a.y2<480);
        const lv_font_t *font=lv_obj_get_style_text_font(p,0);
        for(const char *s=lv_label_get_text(p);*s;){uint32_t cp=next_codepoint(&s);if(cp=='\n'||cp=='\r')continue;lv_font_glyph_dsc_t d;
            if(!lv_font_get_glyph_dsc(font,&d,cp,0)){fprintf(stderr,"missing glyph U+%04X in %s\n",(unsigned)cp,lv_label_get_text(p));assert(!"missing supplied/fallback font glyph");}}
    }
    for(unsigned i=0;i<lv_obj_get_child_count(p);++i)check_labels(lv_obj_get_child(p,(int32_t)i));
}
static void layout(app_ui_t *ui)
{
    lv_obj_update_layout(ui->screen);check_labels(ui->screen);
    lv_obj_t *zero = find(ui->screen, "姿态归零");
    lv_obj_t *calibrate = find(ui->screen, "漂移校准");
    lv_obj_t *level_button = find(ui->screen, "水平仪");
    assert(zero && calibrate && level_button);
    lv_area_t a, b, c;
    lv_obj_get_coords(lv_obj_get_parent(zero), &a);
    lv_obj_get_coords(lv_obj_get_parent(calibrate), &b);
    lv_obj_get_coords(lv_obj_get_parent(level_button), &c);
    assert(a.x2 < b.x1 && b.x2 < c.x1);
    assert(lv_obj_get_scroll_y(ui->content) == 0);
}
static void capture(app_ui_t *ui,const char *name)
{
    lv_refr_now(NULL);lv_obj_update_layout(ui->screen);check_labels(ui->screen);
    char path[512];snprintf(path,sizeof(path),"%s/%s.ppm",output,name);
    FILE *f=fopen(path,"wb");assert(f);fprintf(f,"P6\n480 480\n255\n");
    for(unsigned i=0;i<480*480;++i){uint16_t p=framebuffer[i];uint8_t rgb[]={((p>>11)&31)*255/31,((p>>5)&63)*255/63,(p&31)*255/31};assert(fwrite(rgb,1,3,f)==3);}assert(!fclose(f));
}
static void level(app_ui_t *ui)
{input(0,0,G,0,0,0);app_open_motion(ui);pose(0,0,10);assert(interest==APP_TELEMETRY_IMU&&find(ui->screen,"静止"));}
static void test_poses(app_ui_t *ui)
{
    level(ui);uint32_t stand=model_hash(ui);capture(ui,"stand");
    pose(40,0,200);assert(find(ui->screen,"倾斜")&&value(ui,0)>35&&fabsf(value(ui,1))<2);
    uint32_t roll=model_hash(ui);assert(roll!=stand);
    pose(0,30,200);assert(value(ui,1)>25&&fabsf(value(ui,0))<2);
    uint32_t pitch=model_hash(ui);assert(pitch!=roll&&pitch!=stand);
    pose(40,-25,200);capture(ui,"tilt");
    pose(0,0,200);uint32_t flat=model_hash(ui);
    feed(0,0,G,0,0,90,35);assert(find(ui->screen,"旋转")&&value(ui,2)>50);
    uint32_t yaw=model_hash(ui);assert(yaw!=flat);capture(ui,"rotate");
    lv_obj_t *zero=find(ui->screen,"姿态归零");assert(zero);
    lv_obj_send_event(lv_obj_get_parent(zero),LV_EVENT_CLICKED,NULL);lv_refr_now(NULL);
    assert(fabsf(value(ui,0))<1&&fabsf(value(ui,1))<1&&fabsf(value(ui,2))<1&&model_hash(ui)!=yaw);
    printf("PASS actual model pixels respond to roll/pitch/yaw; angle labels and zero button reset orientation (hashes %08x %08x %08x %08x)\n",stand,roll,pitch,yaw);
}
static void test_actions(app_ui_t *ui)
{
    level(ui);feed(0,0,G+4,0,0,0,15);assert(find(ui->screen,"移动"));layout(ui);
    level(ui);for(unsigned i=0;i<20;++i)feed(i&1?5:-5,0,G,0,0,0,1);assert(find(ui->screen,"摇晃"));layout(ui);
    level(ui);feed(0,0,G*2.3f,0,0,0,10);assert(find(ui->screen,"冲击"));layout(ui);
    level(ui);feed(0,0,0,0,0,0,10);assert(find(ui->screen,"失重"));layout(ui);
    puts("PASS real telemetry-driven action labels: still, tilted, turning, moving, shaking, impact and freefall");
}
static void test_invalid_and_sleep(app_ui_t *ui)
{
    level(ui);pose(20,15,100);uint32_t hash=model_hash(ui);float roll=value(ui,0),pitch=value(ui,1),yaw=value(ui,2);
    sample.imu.gyro_dps[2]=180;advance(500);assert(model_hash(ui)==hash&&value(ui,0)==roll&&value(ui,1)==pitch&&value(ui,2)==yaw);
    sample.imu_updated_ms-=40;advance(120);assert(model_hash(ui)==hash);
    sample.imu_error=ESP_ERR_TIMEOUT;advance(120);assert(find(ui->screen,"等待采样")&&model_hash(ui)==hash);layout(ui);
    sample.imu_error=ESP_OK;sample.imu_updated_ms=(uint32_t)(now_us/1000);sample.imu.accel_mps2[0]=NAN;
    advance(120);assert(find(ui->screen,"数据异常")&&model_hash(ui)==hash);layout(ui);
    input(0,0,G,0,0,INFINITY);advance(120);assert(find(ui->screen,"数据异常")&&model_hash(ui)==hash);
    unsigned before=interest_updates;ui->power->sleeping=true;advance(40);
    assert(interest==0&&interest_updates==before+1);const unsigned stopped_reads=telemetry_reads;
    feed(0,0,G,0,0,180,50);assert(interest==0&&interest_updates==before+1&&telemetry_reads==stopped_reads&&model_hash(ui)==hash);
    ui->power->sleeping=false;sample.imu_error=ESP_ERR_TIMEOUT;advance(40);
    assert(interest==APP_TELEMETRY_IMU&&interest_updates==before+2&&find(ui->screen,"等待采样"));
    pose(0,0,20);assert(find(ui->screen,"静止"));layout(ui);
    puts("PASS duplicate/old timestamps and invalid/stale telemetry never fake motion; sleep releases IMU once and wake restores subscription");
}
static void test_calibration(app_ui_t *ui)
{
    level(ui);
    for (unsigned i = 0; i < 70; ++i) {
        input(0, 0, G, 0, 0, 8);
        sample.imu.gyro_bias_valid = false;
        advance(20);
    }
    assert(fabsf(value(ui, 2)) < 1);
    for (unsigned i = 0; i < 80; ++i) {
        input(0, 0, G, 0, 0, .45f);
        sample.imu.gyro_stationary = true;
        advance(20);
    }
    assert(fabsf(value(ui, 2)) < 1);
    lv_obj_t *button = find(ui->screen, "漂移校准");
    assert(button);
    lv_obj_send_event(lv_obj_get_parent(button), LV_EVENT_CLICKED, NULL);
    assert(app_ui_modal_present(ui->screen) && find(ui->screen, "屏幕朝上平放\n2 秒后开始"));
    calibration.phase = APP_GYRO_CAL_SAMPLING;
    calibration.remaining_ms = 5000;
    advance(25);
    assert(find(ui->screen, "保持静止\n还需 5 秒"));
    layout(ui);
    app_ui_begin_page(ui, "主页");
    assert(calibration_cancels == 1 && !app_ui_modal_present(ui->screen) && !interest);
    puts("PASS motion page ignores confirmed stationary residual and uncalibrated yaw; calibration modal cancels on exit");
}
static void test_spirit_level(app_ui_t *ui)
{
    level(ui);
    lv_obj_t *entry = find(ui->screen, "水平仪");
    assert(entry);
    lv_obj_send_event(lv_obj_get_parent(entry), LV_EVENT_CLICKED, NULL);
    assert(ui->page_back == app_open_motion && interest == APP_TELEMETRY_IMU);
    pose(0, 0, 10);
    lv_obj_t *centered = find(ui->screen, "已水平");
    assert(centered);
    lv_obj_t *dial = lv_obj_get_child(lv_obj_get_parent(centered), 0);
    lv_obj_t *bubble = lv_obj_get_child(dial, -1);
    assert(bubble && lv_obj_get_x_aligned(bubble) == 0 && lv_obj_get_y_aligned(bubble) == 0);
    capture(ui, "level-flat");
    pose(0, 15, 50);
    assert(find(ui->screen, "倾斜") && find(ui->screen, "+15.0°"));
    assert(lv_obj_get_x_aligned(bubble) < -70 && lv_obj_get_y_aligned(bubble) == 0);
    capture(ui, "level-tilted");
    pose(0, -15, 50);
    assert(find(ui->screen, "-15.0°") && lv_obj_get_x_aligned(bubble) > 70 && lv_obj_get_y_aligned(bubble) == 0);
    pose(15, 0, 50);
    assert(lv_obj_get_x_aligned(bubble) == 0 && lv_obj_get_y_aligned(bubble) < -70);
    pose(-15, 0, 50);
    assert(lv_obj_get_x_aligned(bubble) == 0 && lv_obj_get_y_aligned(bubble) > 70);
    feed(0, 0, G, 0, 80, 0, 10);
    assert(find(ui->screen, "将设备放稳"));
    pose(0, 0, 10);
    advance(300);
    assert(find(ui->screen, "将设备放稳"));
    ui->power->sleeping = true;
    advance(60);
    assert(!interest);
    ui->power->sleeping = false;
    pose(0, 0, 10);
    assert(find(ui->screen, "已水平") && interest == APP_TELEMETRY_IMU);
    lv_obj_update_layout(ui->screen);
    check_labels(ui->screen);
    assert(lv_obj_get_scroll_y(ui->content) == 0);
    ui->page_back(ui);
    assert(find(ui->screen, "姿态"));
    app_ui_begin_page(ui, "主页");
    assert(!interest && !ui->timer && !ui->page_context);
    puts("PASS level center and all four bubble directions, signed readouts, movement/stale rejection, standby and Back");
}

static void click_motion_button(app_ui_t *ui, const char *caption)
{
    lv_obj_t *label = find(ui->screen, caption);
    assert(label);
    lv_obj_send_event(lv_obj_get_parent(label), LV_EVENT_CLICKED, NULL);
}

static float level_value(app_ui_t *ui, unsigned axis)
{
    lv_obj_t *caption = find(ui->screen, "横滚");
    assert(caption && axis < 2);
    lv_obj_t *reading = lv_obj_get_child(lv_obj_get_parent(caption), 2 + axis);
    assert(reading && lv_obj_check_type(reading, &lv_label_class));
    return strtof(lv_label_get_text(reading), NULL);
}

static void test_shared_level_zero(app_ui_t *ui)
{
    app_open_motion(ui);
    pose(18, -12, 80);
    click_motion_button(ui, "姿态归零");
    assert(fabsf(value(ui, 0)) < .01f && fabsf(value(ui, 1)) < .01f && fabsf(value(ui, 2)) < .01f);
    click_motion_button(ui, "水平仪");
    assert(find(ui->screen, "已水平") && fabsf(level_value(ui, 0)) < .01f && fabsf(level_value(ui, 1)) < .01f);
    const float *gravity = sample.imu.accel_mps2;
    feed(gravity[0], gravity[1], gravity[2], 3, 2, 4, 250);
    assert(find(ui->screen, "已水平") && fabsf(level_value(ui, 0)) < .01f && fabsf(level_value(ui, 1)) < .01f);
    pose(0, 0, 50);
    assert(find(ui->screen, "倾斜") && level_value(ui, 0) < -15 && level_value(ui, 1) > 10);
    feed(0, 0, -G, 0, 0, 0, 10);
    assert(find(ui->screen, "将设备放稳"));
    pose(18, -12, 20);
    assert(find(ui->screen, "已水平"));
    ui->page_back(ui);
    pose(18, -12, 10);
    assert(fabsf(value(ui, 0)) < 1 && fabsf(value(ui, 1)) < 1);

    app_ui_begin_page(ui, "主页");
    assert(!interest);
    app_open_motion(ui);
    pose(18, -12, 10);
    click_motion_button(ui, "水平仪");
    assert(find(ui->screen, "已水平"));
    ui->page_back(ui);
    pose(0, 0, 15);
    advance(300);
    click_motion_button(ui, "姿态归零");
    assert(find(ui->screen, "将设备放稳"));
    click_motion_button(ui, "水平仪");
    pose(8, -5, 10);
    assert(find(ui->screen, "已水平") && fabsf(level_value(ui, 0)) < .01f);
    ui->page_back(ui);
    advance(300);
    click_motion_button(ui, "姿态归零");
    pose(18, -12, 20);
    click_motion_button(ui, "水平仪");
    assert(find(ui->screen, "已水平"));

    ui->page_back(ui);
    pose(0, 0, 80);
    click_motion_button(ui, "姿态归零");
    click_motion_button(ui, "水平仪");
    assert(find(ui->screen, "已水平"));
    puts("PASS shared pose/level zero on a double-axis tilt, reopen and home, gyro drift rejection, invalid zero preservation, and re-zero");
}

static void test_board_sample_zero(app_ui_t *ui)
{
    app_open_motion(ui);
    advance(300);
    click_motion_button(ui, "姿态归零");
    assert(find(ui->screen, "将设备放稳"));
    /* Recorded COM40 gravity and rates while stationary flag remained false. */
    feed(-.538f, -.229f, 8.863f, 8.578f, 3.187f, -.078f, 1);
    assert(find(ui->screen, "已归零"));
    feed(-.538f, -.229f, 8.863f, 8.578f, 3.187f, -.078f, 200);
    assert(fabsf(value(ui, 0)) < 1 && fabsf(value(ui, 1)) < 1 && fabsf(value(ui, 2)) < 1);
    click_motion_button(ui, "水平仪");
    assert(find(ui->screen, "已水平"));
    ui->page_back(ui);
    pose(0, 0, 60);
    click_motion_button(ui, "姿态归零");
    puts("PASS queued pose zero uses the next real gravity frame and stays centered with the recorded AC101S transverse drift");
}

int main(int argc,char **argv)
{
    assert(argc==2);output=argv[1];setbuf(stdout,NULL);lv_init();
    lv_display_t *display=lv_display_create(480,480);assert(display);
    lv_display_set_color_format(display,LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display,draw_buffer,NULL,sizeof(draw_buffer),LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display,flush);app_power_t power={0};app_ui_t ui={.power=&power};
    test_poses(&ui);test_actions(&ui);test_invalid_and_sleep(&ui);test_calibration(&ui);
    test_spirit_level(&ui);
    test_shared_level_zero(&ui);
    test_board_sample_zero(&ui);
    for(unsigned i=0;i<100;++i){level(&ui);feed(0,0,G,0,0,60,5);app_ui_begin_page(&ui,"主页");assert(!interest&&!ui.timer&&!ui.page_context&&lv_mem_test()==LV_RESULT_OK);}
    lv_obj_delete(ui.screen);lv_display_delete(display);assert(lv_mem_test()==LV_RESULT_OK);lv_deinit();
    printf("PASS 100 actual motion/home rebuilds, real model draws, all labels within 480px, supplied-font glyphs and LVGL allocator integrity (%u scheduler ticks)\n",dirty_calls);
    return 0;
}
