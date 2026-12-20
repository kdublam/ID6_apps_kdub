/* Shared camera picture for the bitmap HUD workers. The HMI supplies real GPS
 * matches; the worker owns the HUD and never starts a second HUD sender. */
#ifndef DECK_CAMERA_OVERLAY_H
#define DECK_CAMERA_OVERLAY_H

static struct deck_alert {
    int kind, limit, dist, range, orange, camera_only;
} deck_alert;
static unsigned deck_alert_seen, deck_alert_revision;

static int deck_read_int(const char **s)
{
    int v=0,sign=1;
    while(**s==' '||**s=='\t')++*s;
    if(**s=='-'){sign=-1;++*s;}
    while(**s>='0'&&**s<='9'&&v<100000){v=v*10+(**s-'0');++*s;}
    return sign*v;
}
static void deck_alert_poll(unsigned now)
{
    char buf[96];
    struct deck_alert a;
    const char *s=buf;
    if(deck_alert_seen && now-deck_alert_seen<200000u)return;
    deck_alert_seen=now;
    memset(&a,0,sizeof a);
    if(read_small("/dev/shmem/huddeck-camera",buf,sizeof buf)>0){
        a.kind=deck_read_int(&s);a.limit=deck_read_int(&s);a.dist=deck_read_int(&s);
        a.range=deck_read_int(&s);a.orange=deck_read_int(&s);
        if(a.kind<1||a.kind>3||a.range<100||a.range>1500||a.limit<0||a.limit>250)a.kind=0;
    }
    a.camera_only=read_small("/var/opt/hmi/data/ID5/Plugins/HUDDeck/huddeck-camera-only",buf,sizeof buf)>=0;
    if(a.kind!=deck_alert.kind||a.limit!=deck_alert.limit||a.dist!=deck_alert.dist||
       a.range!=deck_alert.range||a.orange!=deck_alert.orange||a.camera_only!=deck_alert.camera_only){
        deck_alert=a;++deck_alert_revision;
    }
}
static int deck_alert_override(void){return deck_alert.kind||deck_alert.camera_only;}
static void deck_alert_draw(struct bmp *b)
{
    int x,y,i,w=b->w,h=b->h;
    u32 color=deck_alert.orange?0xffffa030u:0xffffffffu;
    if(!deck_alert_override())return;
    bmp_init(b,w,h,0);
    if(!deck_alert.kind)return;
    x=w/4; y=h/5;
    if(deck_alert.kind==2){
        /* Three-section traffic light, with a dedicated red indicator. */
        bmp_rect(b,x-5,y-3,x+19,y+44,color);
        bmp_rect(b,x-2,y,x+16,y+41,0xff101010u);
        for(i=0;i<3;i++)bmp_rect(b,x+2,y+3+i*13,x+12,y+13+i*13,i==0?0xffff3030u:0xff464646u);
    }else{
        /* Camera with a lens and a small mounting bracket. */
        bmp_rect(b,x-10,y+9,x+34,y+41,color);
        bmp_rect(b,x+2,y+14,x+23,y+36,0xff101010u);
        bmp_rect(b,x+7,y+19,x+18,y+31,color);
        bmp_rect(b,x+34,y+17,x+47,y+32,color);
        bmp_rect(b,x+12,y+41,x+17,y+49,color);
    }
    if(deck_alert.limit>0 && deck_alert.kind!=2){
        int n=deck_alert.limit, dx=w*3/4+16;
        do {bmp_digit(b,n%10,dx,y+8,17,30,3,color);dx-=20;n=(int)sl_udiv((u32)n,10);}while(n);
    }
    if(deck_alert.dist>0 && deck_alert.range>0){
        int distance=deck_alert.dist>deck_alert.range?deck_alert.range:deck_alert.dist;
        int bar=(int)sl_udiv((u32)(w-20)*distance,(u32)deck_alert.range);
        bmp_rect(b,10,h-18,10+bar,h-12,color);
    }
}
#endif
