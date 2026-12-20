#ifndef HUDDECK_STYLES_H
#define HUDDECK_STYLES_H

/* Additional bitmap renderers from the sport worker share the same canvas and
 * transport. The active hardware driver determines the destination surface. */
extern int deck_mh_shift,deck_mh_tyre_unit;
void deck_mh_frame(struct bmp *,int,char,const char *);
void deck_mh_curve(struct bmp *,int,char,const char *);
void deck_mh_temps(struct bmp *,int,int);
void deck_mh_tyres(struct bmp *,const int *,const int *,int);
static int deck_style=1,deck_cool=-999,deck_oil=-999,deck_pressure[4]={-1,-1,-1,-1},deck_temp[4]={-999,-999,-999,-999},deck_auto_tyres;
static unsigned deck_style_revision,deck_poll_at,deck_tyres_at,deck_stopped_at;
static int deck_style_custom(void){return deck_style==0||deck_style>=5;}
static int deck_value(const char *name,int fallback){
    char path[200],buf[24];
    snprintf(path,sizeof path,"%s/%s",g_dir,name);
    return read_small(path,buf,sizeof buf)>0?sl_text_int(buf,fallback):fallback;
}
static int deck_car_value(const char *text,const char *key,int fallback){
    const char *p=text;
    while(*p){
        const char *q=p,*k=key;
        while(*k&&*q==*k){++q;++k;}
        if(!*k&&*q==' ')return deck_read_int(&q);
        while(*p&&*p!='\n')++p;
        if(*p)++p;
    }
    return fallback;
}
static void deck_style_poll(const struct sl_car *car,u32 now){
    char buf[256],path[200];
    int changed=0,i,v,style;
    if(deck_poll_at&&now-deck_poll_at<200000u)return;
    deck_poll_at=now;
    style=deck_value("hud-style",1);
    if(style!=deck_style){deck_style=style;changed=1;}
    if(car->v[6]!=0||!deck_stopped_at)deck_stopped_at=now;
    v=deck_style==9&&car->v[6]==0&&now-deck_stopped_at>=(u32)deck_value("sport-tyre-delay",2)*1000000u;
    if(v!=deck_auto_tyres){deck_auto_tyres=v;changed=1;}
    if(deck_style==7||deck_auto_tyres){
        if(g_veh&&(!deck_tyres_at||now-deck_tyres_at>=5000000u)){
            deck_tyres_at=now;
            dsi_send(g_veh,0x05,0x00,0xC02,1,0,0);
            dsi_send(g_veh,0x05,0x00,0xC09,1,0,0);
        }
        snprintf(path,sizeof path,"%s/sport-tyre-unit",g_dir);
        read_small(path,buf,sizeof buf);
        v=buf[0]=='p'?1:buf[0]=='k'?2:0;
        if(v!=deck_mh_tyre_unit){deck_mh_tyre_unit=v;changed=1;}
        for(i=0;i<4;i++){
            int p=g_tyre_p_us&&now-g_tyre_p_us<30000000u&&g_tyre_p[i]<0xFFF0?(int)g_tyre_p[i]:-1;
            int t=g_tyre_t_us&&now-g_tyre_t_us<30000000u&&g_tyre_t[i]<0xFFF0?(int)g_tyre_t[i]-40:-999;
            if(p<20||p>500)p=-1;
            if(t < -40||t>150)t=-999;
            if(p!=deck_pressure[i]||t!=deck_temp[i]){deck_pressure[i]=p;deck_temp[i]=t;changed=1;}
        }
    }
    if(deck_style==8){
        read_small(SLP_CAR,buf,sizeof buf);
        int c=deck_car_value(buf,"coolant",-999),o=deck_car_value(buf,"oil",-999);
        if(o==0&&c>40)o=-999;
        if(c!=deck_cool||o!=deck_oil){deck_cool=c;deck_oil=o;changed=1;}
    }
    if(changed)++deck_style_revision;
}
static void deck_style_draw(struct bmp *target,int rpm,char gear,const char *mode,int shift,int range)
{
    static struct bmp b;
    int w=target->w,h=target->h,x,y,row;
    if(!deck_style_custom())return;
    deck_mh_shift=shift;
    switch(deck_style){
    case 0: {
        int i,lit=rpm>0?(int)sl_udiv((u32)rpm*12,(u32)(range>0?range:8000)):0;
        int v=rpm>0?rpm:0,dx=207;
        bmp_init(&b,250,116,0);
        for(i=0;i<12;i++)bmp_rect(&b,8+i*19,15,25+i*19,34,i<lit?(rpm>=shift?0xffff3030u:0xffffffffu):0xff505050u);
        if(gear>='1'&&gear<='9')bmp_digit(&b,gear-'0',12,53,30,43,5,0xffffffffu);
        do{bmp_digit(&b,v%10,dx,52,17,31,3,0xffffffffu);dx-=20;v=(int)sl_udiv((u32)v,10);}while(v);
        break;
    }
    case 6: deck_mh_curve(&b,rpm,gear,mode);break;
    case 7: deck_mh_tyres(&b,deck_pressure,deck_temp,190);break;
    case 8: deck_mh_temps(&b,deck_cool,deck_oil);break;
    case 9: if(deck_auto_tyres){deck_mh_tyres(&b,deck_pressure,deck_temp,190);break;} /* fall through */
    default: deck_mh_frame(&b,rpm,gear,mode);break;
    }
    bmp_init(target,w,h,0);
    x=(w-b.w)/2;y=(h-b.h)/2;
    if(x<0||y<0)return;
    for(row=0;row<b.h;row++)memcpy(target->px+(row+y)*w+x,b.px+row*b.w,(unsigned long)b.w*sizeof(u32));
}
#endif
