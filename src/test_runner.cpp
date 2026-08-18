// ============================================================================
// test_runner.cpp — 截图模式 (--shot)
// ============================================================================
#include "test_runner.h"
#include "viewer.h"
#include "log.h"
#include "gl_helpers.h"

#include <cstdio>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

static std::string testOutDir() {
    return ".";
}

static void saveBMP(const char* path, const uint8_t* rgba, int w, int h) {
    FILE* fp = fopen(path, "wb");
    if (!fp) return;
    int rowSize = ((w * 3 + 3) / 4) * 4;
    int fileSize = 54 + rowSize * h;
    unsigned char header[54] = {};
    header[0]='B'; header[1]='M';
    *(int*)(header+2)=fileSize;
    *(int*)(header+10)=54;
    *(int*)(header+14)=40;
    *(int*)(header+18)=w; *(int*)(header+22)=h;
    *(short*)(header+26)=1; *(short*)(header+28)=24;
    *(int*)(header+34)=rowSize*h;
    fwrite(header,1,54,fp);
    std::vector<uint8_t> row(rowSize,0);
    for(int y=h-1;y>=0;y--){
        for(int x=0;x<w;x++){
            const uint8_t* px=rgba+(y*w+x)*4;
            row[x*3]=px[2]; row[x*3+1]=px[1]; row[x*3+2]=px[0];
        }
        fwrite(row.data(),1,rowSize,fp);
    }
    fclose(fp);
}

// ============================================================================
// Screenshot mode
// ============================================================================
static int s_shotWaitFrames = 0;
bool runShotMode(const std::string& shotOut) {
    if (!g_viewer.dimsLoaded || !g_pixelBuffer) return false;
    // MPV视频(isVideo/isAnimatedGif) 或 内置动画播放器(GIF/WebP/FCP/Cursor/WebM,
    // textureIsAnimOwned=true) 都需等待足够帧数: 让首帧就绪 + 底部控制面板 alpha
    // 淡入完成(spd=8, ~130帧@150fps 达 alpha≈1), 否则截图时面板尚未显示。
    bool isAnim = g_viewer.isVideo || g_viewer.isAnimatedGif || g_viewer.textureIsAnimOwned;
    int maxWait = isAnim ? 90 : 0;
    if (s_shotWaitFrames < maxWait) { s_shotWaitFrames++; return false; }
    int w = g_fboW, h = g_fboH;
    std::string outFile = shotOut.empty() ? testOutDir() + "\\fcc_shot.bmp" : shotOut;
    saveBMP(outFile.c_str(), g_pixelBuffer, w, h);
    dbgPrint("[shot] %dx%d -> %s\n",w,h,outFile.c_str());
    return true;
}
