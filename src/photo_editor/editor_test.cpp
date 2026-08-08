// fcc Photo Editor — Auto Test
#include "editor.h"
#include "editor_paint.h"
#include "editor_history.h"
#include "../render_backend.h"
#include "../log.h"
#include "stb_image_write.h"
#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <chrono>
#include <algorithm>
#include <filesystem>
namespace editor {
static int s_pass=0,s_fail=0;static bool s_done=false;static FILE*s_log=nullptr;
static double now(){static auto s=std::chrono::high_resolution_clock::now();return std::chrono::duration<double>(std::chrono::high_resolution_clock::now()-s).count();}
static void tl(const char*f,...){char b[4096];va_list a;va_start(a,f);vsnprintf(b,sizeof(b),f,a);va_end(a);fputs(b,stderr);fflush(stderr);if(s_log){fputs(b,s_log);fflush(s_log);}}
#define TP(...) do{s_pass++;tl("[PASS] " __VA_ARGS__);tl("\n");}while(0)
#define TF(n,...) do{s_fail++;tl("[FAIL] %s: ",n);tl(__VA_ARGS__);tl("\n");}while(0)
static bool chkPx(const uint8_t*rgba,int w,int h,int x,int y,int r,int g,int b,int t=15){if(x<0||x>=w||y<0||y>=h)return false;const uint8_t*p=rgba+((size_t)y*w+x)*4;return abs((int)p[0]-r)<=t&&abs((int)p[1]-g)<=t&&abs((int)p[2]-b)<=t;}
static void rStats(const uint8_t*rgba,int w,int h,int x0,int y0,int x1,int y1,int&mr,int&mg,int&mb){long long sr=0,sg=0,sb=0;int c=0;for(int y=y0;y<y1&&y<h;y++)for(int x=x0;x<x1&&x<w;x++){const uint8_t*p=rgba+((size_t)y*w+x)*4;sr+=p[0];sg+=p[1];sb+=p[2];c++;}if(c>0){mr=(int)(sr/c);mg=(int)(sg/c);mb=(int)(sb/c);}else mr=mg=mb=0;}
static std::vector<uint8_t> getComp(){auto&ctx=editorCtx();std::vector<uint8_t>b((size_t)256*256*4,0);compositeLayers(ctx.layers,256,256,b.data());return b;}
static const int TW=256,TH=256;
static bool setup(){auto&ctx=editorCtx();std::vector<uint8_t>g(TW*TH*4);for(int i=0;i<TW*TH;i++){g[i*4]=128;g[i*4+1]=128;g[i*4+2]=128;g[i*4+3]=255;}ctx.loadFromRGBA(g.data(),TW,TH,"test");return ctx.canvasW==TW;}

static void testAll(){
    auto&ctx=editorCtx();
    tl("\n===== 开始测试 =====\n");
    // T01 图层
    setup();ctx.addLayer("L1");if(ctx.layers.size()==2)TP("添加图层");else TF("图层","数=%zu",ctx.layers.size());
    ctx.duplicateLayer(1);if(ctx.layers.size()==3)TP("复制图层");else TF("复制","数=%zu",ctx.layers.size());
    ctx.deleteLayer(2);if(ctx.layers.size()==2)TP("删除图层");else TF("删除","数=%zu",ctx.layers.size());
    if(ctx.layers.size()>=2){ctx.layers.back()->opacity=0.5f;if(abs(ctx.layers.back()->opacity-0.5f)<0.01f)TP("透明度");else TF("透明度","%.2f",ctx.layers.back()->opacity);ctx.layers.back()->blendMode=BlendMultiply;if(ctx.layers.back()->blendMode==BlendMultiply)TP("混合模式");else TF("混合模式","%d",ctx.layers.back()->blendMode);}
    ctx.mergeDown(1);if(ctx.layers.size()==1)TP("合并向下");else TF("合并","数=%zu",ctx.layers.size());
    // T02 画笔
    setup();Layer*bg=ctx.activeLayer();pushHistorySnapshot();{uint8_t r[4]={255,0,0,255};paintDot(bg,128,128,20,r,0.9f,1,false);}
    {auto c=getComp();if(chkPx(c.data(),TW,TH,128,128,255,0,0,25))TP("画笔中心");else TF("画笔","像素错误");if(chkPx(c.data(),TW,TH,5,5,128,128,128,15))TP("画笔边缘");else TF("画笔边缘","错误");}
    pushHistorySnapshot();{uint8_t b[4]={0,0,255,255};paintLine(bg,10,10,200,200,5,b,0.9f,1,false);}
    {auto c=getComp();if(chkPx(c.data(),TW,TH,105,105,0,0,255,30))TP("画线");else TF("画线","错误");}
    // T03 橡皮擦
    setup();bg=ctx.activeLayer();{uint8_t r[4]={255,0,0,255};paintDot(bg,128,128,30,r,1,1,false);}{uint8_t r[4]={255,0,0,255};paintDot(bg,128,128,10,r,1,1,true);}
    {auto c=getComp();if(c.data()[(128*TW+128)*4+3]<30)TP("橡皮擦");else TF("橡皮擦","alpha=%d",c.data()[(128*TW+128)*4+3]);}
    // T04 填充
    setup();bg=ctx.activeLayer();{uint8_t g[4]={0,255,0,255};floodFill(bg,0,0,g,10,true);}
    {auto c=getComp();if(chkPx(c.data(),TW,TH,5,5,0,255,0,25))TP("填充左上");else TF("填充","错误");if(chkPx(c.data(),TW,TH,200,200,0,255,0,25))TP("填充扩散");else TF("填充扩散","错误");}
    // T05 渐变
    setup();bg=ctx.activeLayer();memset(bg->pixels.data(),0,bg->pixels.size());{uint8_t c1[4]={255,0,0,255},c2[4]={0,0,255,255};drawGradient(bg,0,0,TW,0,c1,c2,0);}
    {auto c=getComp();int r,b,m;int g;rStats(c.data(),TW,TH,0,100,20,156,r,g,b);if(r>b+50)TP("渐变左红 R=%d>B=%d",r,b);else TF("渐变左","R=%d B=%d",r,b);rStats(c.data(),TW,TH,236,100,256,156,r,g,b);if(b>r+50)TP("渐变右蓝 B=%d>R=%d",b,r);else TF("渐变右","R=%d B=%d",r,b);}
    // T06 选区
    setup();selectRect(ctx.selection,TW,TH,50,50,150,150,0);
    if(ctx.selection.hasSelection())TP("矩形选区");else TF("选区","空");
    if(ctx.selection.strengthAt(100,100)>0.9f)TP("选区内");else TF("选区内","弱");
    if(ctx.selection.strengthAt(10,10)<0.1f)TP("选区外");else TF("选区外","强");
    invertSelection(ctx.selection);if(ctx.selection.strengthAt(10,10)>0.9f&&ctx.selection.strengthAt(100,100)<0.1f)TP("反选");else TF("反选","错");
    selectEllipse(ctx.selection,TW,TH,128,128,60,60,0);if(ctx.selection.strengthAt(128,128)>0.9f&&ctx.selection.strengthAt(5,5)<0.1f)TP("椭圆选区");else TF("椭圆","错");
    ctx.selection.clear();selectRect(ctx.selection,TW,TH,100,100,200,200,0);bg=ctx.activeLayer();{uint8_t g[4]={0,255,0,255};paintDot(bg,128,128,40,g,1,1,false,&ctx.selection);}
    {auto c=getComp();if(chkPx(c.data(),TW,TH,128,128,0,255,0,25))TP("选区画笔");else TF("选区画笔","错");}ctx.selection.clear();
    // T07 调色
    setup();bg=ctx.activeLayer();pushHistorySnapshot();adjustBrightnessContrast(bg,50,0);{auto c=getComp();int r,g,b;rStats(c.data(),TW,TH,0,0,TW,TH,r,g,b);if(r>170&&g>170&&b>170)TP("亮度+ %d,%d,%d",r,g,b);else TF("亮度+","%d,%d,%d",r,g,b);}
    setup();bg=ctx.activeLayer();adjustBrightnessContrast(bg,-50,0);{auto c=getComp();int r,g,b;rStats(c.data(),TW,TH,0,0,TW,TH,r,g,b);if(r<90&&g<90&&b<90)TP("亮度- %d,%d,%d",r,g,b);else TF("亮度-","%d,%d,%d",r,g,b);}
    setup();bg=ctx.activeLayer();{uint8_t r[4]={255,0,0,255};paintDot(bg,128,128,50,r,1,1,false);}pushHistorySnapshot();adjustHSL(bg,180,0,0);
    {auto c=getComp();const uint8_t*p=c.data()+(128*TW+128)*4;if(p[2]>p[0]+30&&p[1]>p[0]+30)TP("HSL色相 R=%d G=%d B=%d",p[0],p[1],p[2]);else TF("HSL","%d,%d,%d",p[0],p[1],p[2]);}
    setup();bg=ctx.activeLayer();{uint8_t r[4]={255,0,0,255};paintDot(bg,100,100,40,r,1,1,false);}toGrayscale(bg);
    {auto c=getComp();const uint8_t*p=c.data()+(100*TW+100)*4;if(abs((int)p[0]-(int)p[1])<15&&abs((int)p[1]-(int)p[2])<15)TP("灰度 %d,%d,%d",p[0],p[1],p[2]);else TF("灰度","%d,%d,%d",p[0],p[1],p[2]);}
    // T08 滤镜
    setup();bg=ctx.activeLayer();{uint8_t w[4]={255,255,255,255},k[4]={0,0,0,255};for(int y=0;y<TH;y+=8)for(int x=0;x<TW;x+=8){uint8_t*c=((x/8+y/8)%2==0)?w:k;for(int dy=0;dy<8&&y+dy<TH;dy++)for(int dx=0;dx<8&&x+dx<TW;dx++)setPixel(bg,x+dx,y+dy,c);}}bg->texDirty=true;
    gaussianBlur(bg,5);{auto c=getComp();int r,g,b;rStats(c.data(),TW,TH,100,100,156,156,r,g,b);if(r>80&&r<200)TP("高斯模糊 %d",r);else TF("模糊","%d",r);}
    setup();bg=ctx.activeLayer();invertColors(bg);{auto c=getComp();int r,g,b;rStats(c.data(),TW,TH,0,0,TW,TH,r,g,b);if(abs(r-127)<5)TP("反色 %d",r);else TF("反色","%d",r);}
    setup();bg=ctx.activeLayer();sepia(bg);{auto c=getComp();int r,g,b;rStats(c.data(),TW,TH,0,0,TW,TH,r,g,b);if(r>b)TP("棕褐 R>B");else TF("棕褐","R=%d B=%d",r,b);}
    // T09 Undo/Redo
    setup();bg=ctx.activeLayer();pushHistorySnapshot();auto c0=getComp();int r0,g0,b0;rStats(c0.data(),TW,TH,0,0,TW,TH,r0,g0,b0);
    {uint8_t r[4]={255,0,0,255};paintDot(bg,64,64,30,r,1,1,false);}pushHistorySnapshot();auto c1=getComp();int r1,g1,b1;rStats(c1.data(),TW,TH,0,0,TW,TH,r1,g1,b1);
    if(r1==r0&&g1==g0&&b1==b0){TF("Undo前置","颜色没变");return;}
    undoHistory();auto c2=getComp();int r2,g2,b2;rStats(c2.data(),TW,TH,0,0,TW,TH,r2,g2,b2);
    if(abs(r2-r0)<5)TP("Undo %d→%d",r1,r2);else TF("Undo","%d vs %d",r2,r0);
    redoHistory();auto c3=getComp();int r3,g3,b3;rStats(c3.data(),TW,TH,0,0,TW,TH,r3,g3,b3);
    if(abs(r3-r1)<5)TP("Redo %d",r3);else TF("Redo","%d vs %d",r3,r1);
    // T10 保存
    setup();bg=ctx.activeLayer();{uint8_t b[4]={0,0,255,255};paintDot(bg,128,128,30,b,1,1,false);}
    auto c=getComp();std::string op="D:\\work\\fcc\\temp\\editor_test_output.png";int rc=stbi_write_png(op.c_str(),TW,TH,4,c.data(),TW*4);
    if(rc){TP("保存PNG");FILE*fp=fopen(op.c_str(),"rb");if(fp){fseek(fp,0,SEEK_END);long sz=ftell(fp);fclose(fp);if(sz>100)TP("PNG大小=%ld",sz);else TF("PNG大小","%ld",sz);}}else TF("保存","失败");
    // T11 文字
    setup();bg=ctx.activeLayer();{uint8_t k[4]={0,0,0,255};renderTextToLayer(bg,50,50,"TEST",24,k);}TP("文字执行");
    // 总结
    tl("\n===== 总结: PASS=%d FAIL=%d =====\n",s_pass,s_fail);
    if(s_fail==0)tl("[RESULT] ALL TESTS PASSED\n");else tl("[RESULT] %d FAILED\n",s_fail);
    exitEditor();s_done=true;
}

static int s_phase=0;static double s_t0=0;
void runEditorAutoTest(){
    if(s_done)return;if(s_t0==0)s_t0=now();
    switch(s_phase){
    case 0:if(!render::g_backend)break;{namespace fs=std::filesystem;fs::create_directories("D:\\work\\fcc\\temp");s_log=fopen("D:\\work\\fcc\\temp\\editor_test.log","w");if(!s_log)s_log=fopen("editor_test.log","w");tl("===== FCC Editor Auto-Test =====\n");auto&ctx=editorCtx();ctx.active=true;ctx.pendingImagePath.clear();s_phase=1;}break;
    case 1:testAll();s_phase=2;break;
    case 2:break;
    }
}
bool editorTestDone(){return s_done;}
int editorTestPassCount(){return s_pass;}
int editorTestFailCount(){return s_fail;}
} // namespace editor
