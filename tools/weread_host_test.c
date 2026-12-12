#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include "weread_checkpoint.h"
#include "weread_index.h"
#include "zip_reader.h"
#include "read_pico_transfer.h"
#include "cJSON.h"
#include "zlib.h"
#ifdef _WIN32
#include <io.h>
#include <direct.h>
#define fsync _commit
#define mkdir(p,m) _mkdir(p)
#define ftruncate _chsize
static const char *find_body(const char *s, const char *key) {
    while (*s && strncasecmp(s,key,strlen(key))) ++s;
    return *s ? s : NULL;
}
#define strcasestr find_body
#endif
#define strlcpy(out,s,n) ((size_t)snprintf(out,n,"%s",s))
#define ESP_LOGI(tag,...) do { if (0) printf(__VA_ARGS__); } while(0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define EXT_RAM_BSS_ATTR
#define WR_DIR "."
#define WR_MAX_SHELF 8192
#define HTML_TEXT_MAX_BYTES ZIP_OUTPUT_MAX
#define heap_caps_calloc(n,m,c) calloc(n,m)
#define heap_caps_realloc(p,n,c) realloc(p,n)
#define vTaskDelay(n) ((void)0)
#define wr_heap_probe(s) ((void)0)
#define book_webp_is(a,b) false
#define book_gif_is(a,b) false
typedef struct wr_shelf_stream wr_shelf_stream_t;
typedef struct { char referer[8]; } wr_reader_t;
static bool configured, usb, busy, paused, invalid_cover;
static int starts, stops, now, covers, chapters, pause_at;
static const char *err = "";
static read_pico_transfer_status_t sta;
static int64_t esp_timer_get_time(void) { return now; }
bool wr_busy(void) { return busy; }
static bool usb_storage_active(void) { return usb; }
static void ttf_font_cache_clear_all(void) {}
void read_pico_transfer_get_status(read_pico_transfer_status_t *out) { *out = sta; }
esp_err_t read_pico_transfer_get_saved_wifi(char ssid[33], bool *has) {
    *has=configured; strcpy(ssid,"fixture"); return ESP_OK;
}
esp_err_t read_pico_transfer_start(const read_pico_transfer_cfg_t *cfg) {
    assert(cfg->network_only && cfg->mode==READ_PICO_TRANSFER_MODE_STA);
    starts++;
    sta=(read_pico_transfer_status_t){.mode=cfg->mode,.network_only=true,.state=READ_PICO_TRANSFER_STARTING};
    return ESP_OK;
}
bool read_pico_transfer_try_stop_if_idle(void) {
    assert(sta.network_only && !sta.network_ready);
    stops++; sta.state=READ_PICO_TRANSFER_STOPPED; return true;
}
static bool wr_cancelled(void) { return paused; }
static void wr_error_set(const char *msg) { err=msg; }
const char *wr_error_message(void) { return err; }
static void wr_work_progress(unsigned done, unsigned total) {
    assert(total==13); if ((int)done==pause_at) paused=true;
}
static bool wr_reader(const char *a,const char *b,wr_reader_t *r) { (void)a;(void)b;(void)r;return true; }
static char *wr_chapter_content(const char *a,const char *b,wr_reader_t *r,bool *plain,size_t *n) {
    (void)a; (void)b; (void)r;
    ++chapters;
    *plain=chapters%2==0;
    *n=38192;
    char *s=malloc(*n+1);
    memset(s,'X',*n);s[*n]=0;
    const char *prefix=*plain?"A & B\n": "<body><img src='../relative.png'/><img src='/private'/><p>Text</p>";
    memcpy(s,prefix,strlen(prefix));
    return s;
}
static char *wr_http(const char *url,const char *a,const char *b,size_t max,size_t *len) {
    (void)a;(void)b;(void)max;
    assert(!strcmp(url,"https://a.qq.com/cover"));
    ++covers;*len=3;
    return strdup(invalid_cover ? "bad" : "\xff\xd8\xff");
}
// Isolate shard assembly from HTTP and the ESP crypto implementation.
#define heap_caps_malloc(n,c) malloc(n)
static int shard_calls, bad_at;
static bool text_mode;
static bool content_body(const char *b, const char *id, const wr_reader_t *r, char out[1000]) {
    (void)b; (void)id; (void)r; out[0]=0; return true;
}
static void md5(const char *data, size_t bytes, char hash[33]) {
    for (size_t i=0;i<bytes;++i) assert(data[i]=='A');
    memset(hash,'0',32); hash[32]=0;
}
static char *shard_http(const char *url,const char *body,const char *ref,size_t limit,size_t *n) {
    (void)body; (void)ref;
    int k=++shard_calls;
    if (text_mode && k==1) {
        assert(strstr(url,"e_0"));
        *n=12;
        return strdup("{\"bookId\":1}");
    }
    assert(strstr(url,text_mode?"/t_":"/e_"));
    *n=32+(text_mode?25462u:k==1?16976u:16974u);
    assert(*n<limit);
    if (bad_at==-k) *n=33;
    char *buf=malloc(*n+1);
    memset(buf,bad_at==k?'1':'0',32);
    memset(buf+32,'A',*n-32);buf[*n]=0;
    return buf;
}
#include "wr_impl.inc"

static void test_assembly(void) {
    for (int mode=0;mode<2;++mode) {
        text_mode=mode;
        for (int bad=-3;bad<=3;++bad) {
            if (mode && (bad==1 || bad==-1)) continue;
            bad_at=bad;shard_calls=0;
            bool plain=false;size_t bytes=0;
            wr_reader_t reader={0};
            char *out=test_parse_chapter("book","11",&reader,&plain,&bytes);
            assert(plain==text_mode);
            if (bad) { assert(!out); continue; }
            assert(out && bytes==38192 && shard_calls==3);
            for(size_t j=0;j<=bytes;++j) assert(!out[j]);
            free(out);
        }
    }
    puts("PASS two/three shard assembly, 38192 decoded bytes, terminator, short and corrupt shards");
}

static void test_sta(void) {
    assert(wr_network_ensure()==WR_NET_NEED_SETUP && !starts);
    configured=true; usb=true;
    assert(wr_network_ensure()==WR_NET_IN_USE && !starts);
    usb=false;sta.state=READ_PICO_TRANSFER_READY;
    assert(wr_network_ensure()==WR_NET_IN_USE && !starts);
    sta.state=READ_PICO_TRANSFER_STOPPED;
    assert(wr_network_ensure()==WR_NET_CONNECTING && starts==1);
    assert(wr_network_ensure()==WR_NET_CONNECTING && starts==1);
    sta.state=READ_PICO_TRANSFER_READY;sta.network_ready=true;
    wr_network_tick();assert(wr_network_state()==WR_NET_ONLINE);
    busy=true;sta.network_ready=false;sta.state=READ_PICO_TRANSFER_STARTING;
    wr_network_tick();assert(wr_network_state()==WR_NET_RECONNECTING);
    now+=10000000;sta.network_ready=true;sta.state=READ_PICO_TRANSFER_READY;
    wr_network_tick();assert(wr_online() && starts==1);
    sta.network_ready=false;sta.state=READ_PICO_TRANSFER_ERROR;
    wr_network_tick();now+=2000000;wr_network_tick();
    assert(starts==2 && stops==1);
    now+=60000000;wr_network_tick();assert(wr_network_state()==WR_NET_FAILED);
    assert(wr_network_ensure()==WR_NET_CONNECTING);
    sta.state=READ_PICO_TRANSFER_STOPPED;wr_network_tick();wr_network_tick();
    assert(starts==3 && wr_network_state()==WR_NET_OFFLINE);
    assert(wr_network_ensure()==WR_NET_CONNECTING);
    now+=29000000;
    assert(wr_network_ensure()==WR_NET_CONNECTING && starts==4);
    now+=1000000;wr_network_tick();
    assert(wr_network_state()==WR_NET_FAILED && sta.state==READ_PICO_TRANSFER_STOPPED);
    assert(wr_network_ensure()==WR_NET_CONNECTING);
    wr_network_cancel();
    assert(wr_network_state()==WR_NET_OFFLINE && sta.state==READ_PICO_TRANSFER_STOPPED);
    busy=false;
    puts("PASS saved STA, AP/USB, short outage, deadline, explicit stop");
}

static void test_shelf(void) {
    const char *raw="{\"data\":{\"books\":[{\"bookId\":1,\"title\":\"a } \\\"b\",\"wordCount\":80},"
                    "{\"bookId\":\"two\",\"cover\":\"//a.qq.com/cover\",\"nested\":[{},[]]}]},\"errcode\":0}";
    for (size_t step=1;step<strlen(raw);++step) {
        wr_shelf_stream_t *p=wr_shelf_stream_new();
        for (size_t k=0;k<strlen(raw);k+=step)
            assert(!wr_shelf_chunk(raw+k,strlen(raw+k)<step?strlen(raw+k):step,p));
        wr_book_t *books=NULL;uint32_t count=0;bool expired=false;
        assert(wr_shelf_finish(p,true,&expired,&books,&count));
        assert(count==2 && books[0].words==80 && !strcmp(books[1].id,"two") && !covers);
        free(books);
    }
    const char *invalid[]={"{\"books\":[{}", "{\"books\":[{},]}", "{\"errcode\":-2012}", "{\"books\":null}"};
    for(unsigned j=0;j<4;++j) {
        wr_shelf_stream_t *p=wr_shelf_stream_new();
        wr_shelf_chunk(invalid[j],strlen(invalid[j]),p);
        wr_book_t *books=NULL;uint32_t count=0;bool expired=false;
        assert(!wr_shelf_finish(p,true,&expired,&books,&count) && expired==(j==2));
    }
    for(size_t width=WR_RECORD_V1;width<=WR_RECORD_V2;width+=4) {
        FILE *f=fopen("index","w+b");assert(f);
        wr_book_t row={.id="a",.words=44}, out;
        assert(fwrite(&row,width,1,f)==1);rewind(f);
        assert(wr_record_width(f,1)==width && wr_record_width(f,-1)==width);
        assert(wr_record_read(f,width,&out) && out.words==(width==WR_RECORD_V1?0u:44u));fclose(f);
    }
    puts("PASS shelf JSON at every split, malformed/auth errors, zero covers, both record layouts");
}

static void test_resume(int run) {
    wr_book_t book={.id="Ab",.cover="//a.qq.com/cover",.title="Text & XML"};
    wr_chapter_t toc[13]={0};
    wr_download_t t;bool changed;
    chapters=covers=0; pause_at=11;
    assert(wr_checkpoint_open(&t,1,book.id,78,13,&changed));
    assert(!package_book(&book,&t,toc,13) && paused && t.state.done==11);
    assert(wr_checkpoint_close(&t));
    assert(!wr_checkpoint_find(&t,2,book.id) && !wr_checkpoint_find(&t,1,"ab"));
    assert(!wr_checkpoint_open(&t,1,book.id,79,13,&changed) && changed);
    assert(wr_checkpoint_find(&t,1,book.id));
    char path[WR_PATH];assert(wr_download_path(&t,WR_BOOK_FILE,path));
    FILE *f=fopen(path,"ab");assert(f);fputs("incomplete tail",f);fclose(f);
    if(run%2) {
        char marker_path[WR_PATH];assert(wr_download_path(&t,SLOT_A,marker_path));
        f=fopen(marker_path,"wb");assert(f);fputs("torn marker",f);fclose(f);
    }
    paused=false;pause_at=-1;
    assert(wr_checkpoint_open(&t,1,book.id,78,13,&changed));
    assert(t.state.done==(run%2 ? 10u : 11u) && ftell(t.stream[0])==(long)t.state.length[0]);
    assert(package_book(&book,&t,toc,13) && covers==1 && chapters==13+run%2);
    assert(wr_checkpoint_close(&t));
    char name[32];snprintf(name,sizeof(name),"book%d.epub",run);
    assert(!rename(path,name) && wr_checkpoint_remove(1,book.id));
    assert(!wr_checkpoint_find(&t,1,book.id));
}
static void test_discard(void) {
    wr_book_t book={.id="cd",.cover="//a.qq.com/cover"};
    wr_chapter_t toc[13]={0};
    wr_download_t t;
    bool changed;
    chapters=covers=0;
    invalid_cover=true;
    pause_at=1;
    assert(wr_checkpoint_open(&t,5,book.id,42,13,&changed));
    assert(!package_book(&book,&t,toc,13) && paused && t.state.done==1);
    assert(covers==1 && t.state.entries==3); // Invalid JPEG skipped. Text is recoverable.
    assert(wr_checkpoint_close(&t));
    assert(wr_checkpoint_find(&t,5,book.id));
    assert(!wr_checkpoint_open(&t,5,"../cd",42,13,&changed));
    assert(wr_checkpoint_remove(5,book.id) && !wr_checkpoint_find(&t,5,book.id));
    paused=invalid_cover=false;
}

int main(void) {
    test_sta();test_shelf();test_assembly();
    char buf[257];memset(buf,'A',sizeof(buf));
    assert(!restore_order(buf,3));
    for(unsigned i=4;i<=256;++i){buf[i]='\0';assert(restore_order(buf,i));buf[i]='A';}
    strcpy(buf,"YWJj");assert(decode_base64(buf,4)==3 && !strcmp(buf,"abc"));
    for(int i=0;i<5;++i) test_resume(i);
    test_discard();
    puts("PASS invalid cover, confirmed discard, relative media, decode bounds, pause, TOC change, account isolation, torn checkpoint fallback");
}
