#define _POSIX_C_SOURCE 200809L
#include "surface_draw.h"
#include "deck_theme.h"
#include "companions.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void check_guards(const unsigned char *data,size_t total) {
    for (unsigned i=0;i<32;++i) assert(data[i]==0x5b && data[total-32+i]==0x5b);
}

int main(void) {
    const int width=800,height=480,stride=width*4+16;
    const size_t bytes=(size_t)height*stride,total=bytes+64;
    unsigned char *storage=malloc(total),*original=malloc(bytes);
    assert(storage && original);
    memset(storage,0x5b,total);
    struct canvas canvas={storage+32,width,height,stride,canvas_rgba,0x84d5d0};
    struct surface_state state={0};
    state.page=surface_boost;
    surface_draw(canvas,&state);
    memcpy(original,canvas.buffer,bytes);
    surface_draw_themed(canvas,&state,theme_default,0);
    assert(!memcmp(original,canvas.buffer,bytes));
    surface_draw_themed(canvas,&state,100,100);
    assert(!memcmp(original,canvas.buffer,bytes));
    for (unsigned theme=theme_carplay;theme<theme_count;++theme) {
        surface_draw_themed(canvas,&state,theme,0);
        assert(memcmp(original,canvas.buffer,bytes));
        check_guards(storage,total);
    }
    surface_draw_themed(canvas,&state,theme_carplay,0);
    memcpy(original,canvas.buffer,bytes);
    for (unsigned i=1;i<theme_wallpaper_count;++i) {
        surface_draw_themed(canvas,&state,theme_carplay,i);
        assert(memcmp(original,canvas.buffer,bytes));
        check_guards(storage,total);
    }
    for (unsigned theme=theme_default;theme<theme_count;++theme) {
        for (unsigned i=0;i<sizeof companion_pages/sizeof companion_pages[0];++i) {
            state.page=companion_pages[i].kind;
            state.launch_mode=companion_pages[i].id;
            surface_draw_themed(canvas,&state,theme,1);
            check_guards(storage,total);
        }
    }
    const struct deck_theme_settings missing=id6_read_theme("/nonexistent/id6-theme");
    assert(missing.theme==theme_default && missing.wallpaper==0);
    char path[]="/tmp/id6-theme-XXXXXX";
    int fd=mkstemp(path);
    assert(fd>=0);
    const unsigned char saved[]={ 'T',1,theme_carplay,17 };
    assert(write(fd,saved,sizeof saved)==sizeof saved);
    assert(close(fd)==0);
    const struct deck_theme_settings loaded=id6_read_theme(path);
    assert(loaded.theme==theme_carplay && loaded.wallpaper==17);
    assert(unlink(path)==0);
    free(original);free(storage);
    return 0;
}
