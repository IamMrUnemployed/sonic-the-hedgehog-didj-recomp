#include "../pixel3.hpp"
#include "arm_cpu.h"
#include <windows.h>
#include <GL/gl.h>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>
#include <unordered_map>

#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif

#ifndef GL_UNSIGNED_SHORT_5_6_5
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#endif
#ifndef GL_UNSIGNED_SHORT_4_4_4_4
#define GL_UNSIGNED_SHORT_4_4_4_4 0x8033
#endif
#ifndef GL_UNSIGNED_SHORT_5_5_5_1
#define GL_UNSIGNED_SHORT_5_5_5_1 0x8034
#endif

#define GL_FIXED_OES                    0x140C
#define GL_ARRAY_BUFFER_OES             0x8892
#define GL_ELEMENT_ARRAY_BUFFER_OES     0x8893

#define GL_PALETTE4_RGB8_OES            0x8B90
#define GL_PALETTE4_RGBA8_OES           0x8B91
#define GL_PALETTE4_R5_G6_B5_OES        0x8B92
#define GL_PALETTE4_RGBA4_OES           0x8B93
#define GL_PALETTE4_RGB5_A1_OES         0x8B94
#define GL_PALETTE8_RGB8_OES            0x8B95
#define GL_PALETTE8_RGBA8_OES           0x8B96
#define GL_PALETTE8_R5_G6_B5_OES        0x8B97
#define GL_PALETTE8_RGBA4_OES           0x8B98
#define GL_PALETTE8_RGB5_A1_OES         0x8B99

#include "../live.hpp"
struct Texture {
    int w,h;
    size_t extra=0;
    int applied=0;
    std::vector<uint32_t> pixels;
};
static std::unordered_map<GLuint,Texture> sources;
// Limit total extra RGBA storage and bound individual texture uploads.
static size_t usedPixels=0;
static void releaseTexture(GLuint id){
    auto it=sources.find(id);
    if(it==sources.end())return;
    usedPixels-=it->second.extra;
    sources.erase(it);
}
static void uploadTexture(Texture& t){
    t.applied=quality;
    static GLint limit=0;
    if(!limit)glGetIntegerv(GL_MAX_TEXTURE_SIZE,&limit);
    usedPixels-=t.extra;
    t.extra=0;
    const size_t native=size_t(t.w)*t.h;
    for(int factor:{16,8,6,4,3,2}){
        if(factor>quality || t.w*factor>limit || t.h*factor>limit)continue;
        size_t count=native*factor*factor;
        if(count>1048576 || usedPixels+count-native>33554432)continue;
        static std::vector<uint32_t> scaled;
        scaled.resize(count);
        scalePixels(detail(t.pixels.data(),t.w,t.h,true),t.w,t.h,scaled.data(),factor);
        glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,t.w*factor,t.h*factor,0,GL_RGBA,GL_UNSIGNED_BYTE,scaled.data());
        if(glGetError()==GL_NO_ERROR){
            t.extra=count-native;usedPixels+=t.extra;return;
        }
    }
    glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,t.w,t.h,0,GL_RGBA,GL_UNSIGNED_BYTE,t.pixels.data());
}
static void uploadPixels(GLenum target,int level,int w,int h,int border,const std::vector<uint8_t>& rgba){
    GLint name=0;
    if(target==GL_TEXTURE_2D){
        glGetIntegerv(GL_TEXTURE_BINDING_2D,&name);
        if(level==0 && border==0 && w>0 && h>0 && w<=512 && h<=512 && rgba.size()==size_t(w)*h*4){
            Texture& t=sources[name];
            t.w=w;t.h=h;
            t.pixels.resize(w*h);
            std::memcpy(t.pixels.data(),rgba.data(),rgba.size());
            // Many level assets never appear on screen. Scale on first use.
            usedPixels-=t.extra;
            t.extra=0;
            t.applied=quality<0?quality:0;
            glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,w,h,0,GL_RGBA,GL_UNSIGNED_BYTE,t.pixels.data());
            return;
        }
        if(sources.count(name)){
            const auto& t=sources.at(name);
            if(level>0)glTexImage2D(target,0,GL_RGBA,t.w,t.h,0,GL_RGBA,GL_UNSIGNED_BYTE,t.pixels.data());
            releaseTexture(name);
        }
    }
    glTexImage2D(target,level,GL_RGBA,w,h,border,GL_RGBA,GL_UNSIGNED_BYTE,rgba.data());
}
static void refreshBound(GLuint id){
    auto it=sources.find(id);
    if(it==sources.end() || it->second.applied==quality)return;
    GLint alignment=4;
    glGetIntegerv(GL_UNPACK_ALIGNMENT,&alignment);
    glPixelStorei(GL_UNPACK_ALIGNMENT,1);
    uploadTexture(it->second);
    glPixelStorei(GL_UNPACK_ALIGNMENT,alignment);
}
void refreshTextures(){
    GLint bound=0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D,&bound);
    refreshBound(bound);
}
static int g_win_width  = 960;
static int g_win_height = 720;
static int g_vp_x = 0;
static int g_vp_y = 0;
static int g_vp_w = 960;
static int g_vp_h = 720;
bool spellingFrame=false;
static bool g_frame_swapped = false;

void gles_set_window_size(int w, int h) {
    g_win_width  = (w > 0) ? w : 320;
    g_win_height = (h > 0) ? h : 240;

    // Calculate centered 4:3 aspect ratio viewport
    int vh = (g_win_width * 3) / 4;
    int vw = g_win_width;
    if (vh > g_win_height) {
        vh = g_win_height;
        vw = (g_win_height * 4) / 3;
    }
    if(screenConfig.fill && g_win_width*3>g_win_height*4){vw=g_win_width;vh=g_win_height;}
    g_vp_w = (vw > 0) ? vw : 320;
    g_vp_h = (vh > 0) ? vh : 240;
    g_vp_x = (g_win_width - g_vp_w) / 2;
    g_vp_y = (g_win_height - g_vp_h) / 2;

    glViewport(g_vp_x, g_vp_y, g_vp_w, g_vp_h);
}

void gles_apply_viewport() {
    glViewport(g_vp_x, g_vp_y, g_vp_w, g_vp_h);
}

void gles_get_viewport(int& x, int& y, int& w, int& h) {
    x = g_vp_x; y = g_vp_y; w = g_vp_w; h = g_vp_h;
}

bool gles_consume_frame_swapped() {
    bool v = g_frame_swapped;
    g_frame_swapped = false;
    return v;
}

// Host VBO / EBO state
static uint32_t g_next_buf_id = 1;
static std::unordered_map<uint32_t, std::vector<uint8_t>> g_buffers;
static uint32_t g_bound_array_buffer = 0;
static uint32_t g_bound_element_buffer = 0;

struct ArrayPointerState {
    bool     enabled = false;
    int      size    = 3;
    uint32_t type    = GL_FLOAT;
    int      stride  = 0;
    uint32_t ptr     = 0;
    uint32_t vbo_id  = 0;
};

static ArrayPointerState g_vertex_ptr;
static ArrayPointerState g_texcoord_ptr;

static inline float fx_to_f(uint32_t v) {
    return static_cast<float>(static_cast<int32_t>(v)) / 65536.0f;
}

static inline void unpack_rgb565(uint16_t v, uint8_t* rgba) {
    uint8_t r5 = (v >> 11) & 0x1Fu;
    uint8_t g6 = (v >> 5)  & 0x3Fu;
    uint8_t b5 =  v        & 0x1Fu;
    rgba[0] = static_cast<uint8_t>((r5 * 255u + 15u) / 31u);
    rgba[1] = static_cast<uint8_t>((g6 * 255u + 31u) / 63u);
    rgba[2] = static_cast<uint8_t>((b5 * 255u + 15u) / 31u);
    rgba[3] = 255u;
}

static inline void unpack_rgba4444(uint16_t v, uint8_t* rgba) {
    rgba[0] = static_cast<uint8_t>(((v >> 12) & 0xFu) * 17u);
    rgba[1] = static_cast<uint8_t>(((v >> 8)  & 0xFu) * 17u);
    rgba[2] = static_cast<uint8_t>(((v >> 4)  & 0xFu) * 17u);
    rgba[3] = static_cast<uint8_t>(( v        & 0xFu) * 17u);
}

static inline void unpack_rgb5a1(uint16_t v, uint8_t* rgba) {
    uint8_t r5 = (v >> 11) & 0x1Fu;
    uint8_t g5 = (v >> 6)  & 0x1Fu;
    uint8_t b5 = (v >> 1)  & 0x1Fu;
    rgba[0] = static_cast<uint8_t>((r5 * 255u + 15u) / 31u);
    rgba[1] = static_cast<uint8_t>((g5 * 255u + 15u) / 31u);
    rgba[2] = static_cast<uint8_t>((b5 * 255u + 15u) / 31u);
    rgba[3] = (v & 1u) ? 255u : 0u;
}

static int type_byte_size(uint32_t type) {
    switch (type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE:  return 1;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT: return 2;
        case GL_FIXED_OES:
        case GL_FLOAT:          return 4;
        default:                return 4;
    }
}

static float read_component_as_float(const uint8_t* p, uint32_t type) {
    switch (type) {
        case GL_BYTE:
            return static_cast<float>(*reinterpret_cast<const int8_t*>(p));
        case GL_UNSIGNED_BYTE:
            return static_cast<float>(*p);
        case GL_SHORT: {
            int16_t v;
            std::memcpy(&v, p, 2);
            return static_cast<float>(v);
        }
        case GL_UNSIGNED_SHORT: {
            uint16_t v;
            std::memcpy(&v, p, 2);
            return static_cast<float>(v);
        }
        case GL_FIXED_OES: {
            int32_t v;
            std::memcpy(&v, p, 4);
            return static_cast<float>(v) / 65536.0f;
        }
        case GL_FLOAT: {
            float v;
            std::memcpy(&v, p, 4);
            return v;
        }
        default:
            return 0.0f;
    }
}

static const uint8_t* resolve_array_base(ArmCPU& cpu, const ArrayPointerState& st, size_t& max_bytes) {
    if (st.vbo_id != 0) {
        auto it = g_buffers.find(st.vbo_id);
        if (it == g_buffers.end() || st.ptr >= it->second.size()) {
            max_bytes = 0;
            return nullptr;
        }
        max_bytes = it->second.size() - st.ptr;
        return it->second.data() + st.ptr;
    } else {
        if (st.ptr == 0 || (st.ptr & GUEST_MEM_MASK) >= GUEST_MEM_SIZE) {
            max_bytes = 0;
            return nullptr;
        }
        uint32_t off = st.ptr & GUEST_MEM_MASK;
        max_bytes = GUEST_MEM_SIZE - off;
        return cpu.mem + off;
    }
}

static void build_float_stream(
    ArmCPU& cpu,
    const ArrayPointerState& st,
    uint32_t max_vertex_index,
    std::vector<float>& out_floats
) {
    size_t max_bytes = 0;
    const uint8_t* base = resolve_array_base(cpu, st, max_bytes);
    int comp_sz = type_byte_size(st.type);
    int stride = (st.stride > 0) ? st.stride : (st.size * comp_sz);
    uint32_t num_verts = max_vertex_index + 1u;
    out_floats.resize(static_cast<size_t>(num_verts) * static_cast<size_t>(st.size), 0.0f);
    if (!base || stride <= 0) return;

    for (uint32_t i = 0; i < num_verts; ++i) {
        size_t byte_off = static_cast<size_t>(i) * static_cast<size_t>(stride);
        if (byte_off + static_cast<size_t>(st.size * comp_sz) > max_bytes) break;
        const uint8_t* elem = base + byte_off;
        for (int c = 0; c < st.size; ++c) {
            out_floats[static_cast<size_t>(i) * st.size + c] =
                read_component_as_float(elem + c * comp_sz, st.type);
        }
    }
}

template<class Draw>
static void drawScene(const std::vector<float>& vertices,const std::vector<float>& uv,int count,int first,Draw draw){
    refreshTextures();
    if(!screenConfig.fill || g_vp_w*3<=g_vp_h*4){draw();return;}
    const float ratio=4.f*g_vp_h/(3.f*g_vp_w);
    GLint mode;
    glGetIntegerv(GL_MATRIX_MODE,&mode);
    GLfloat p[16],wide[16];
    glGetFloatv(GL_PROJECTION_MATRIX,p);
    std::memcpy(wide,p,sizeof(p));
    for(int i=0;i<16;i+=4)wide[i]*=ratio;
    glMatrixMode(GL_PROJECTION);
    // Match LCD-space HUD anchors independently of texture allocation order.
    bool panel=false,repeat=false;
    int extend=0;
    float left=1e6f,right=-1e6f,top=1e6f,bottom=-1e6f;
    int stride=g_vertex_ptr.size;
    if((first<=0 || (spellingFrame && count==4)) && stride>=2 && vertices.size()>=size_t(4*stride)){
        GLfloat m[16];glGetFloatv(GL_MODELVIEW_MATRIX,m);
        for(size_t i=size_t(std::max(0,first))*stride;i+stride<=vertices.size();i+=stride){
            float x=vertices[i],y=vertices[i+1],z=stride>=3?vertices[i+2]:0;
            float sx=(1+p[12]+p[0]*(m[0]*x+m[4]*y+m[8]*z+m[12]))*160;
            float sy=(1-p[13]-p[5]*(m[1]*x+m[5]*y+m[9]*z+m[13]))*120;
            left=std::min(left,sx);right=std::max(right,sx);
            top=std::min(top,sy);bottom=std::max(bottom,sy);
        }
        auto nearPx=[](float x,float y){return std::abs(x-y)<.8f;};
        panel=nearPx(left,0)&&nearPx(right,320)&&nearPx(top,0)&&nearPx(bottom,240);
        GLint tex;glGetIntegerv(GL_TEXTURE_BINDING_2D,&tex);
        auto it=sources.find(tex);
        if(it!=sources.end()){
            int w=it->second.w,h=it->second.h;
            // The gadget arena is three 128px columns. Keep its parked reward
            // sprites out of the wide view, without changing any ring state.
            if(spellingFrame && first>=0 && count==4){
                if(w==16 && h==16 && nearPx(left,-40) && nearPx(right,-24)
                    && nearPx(top,232) && nearPx(bottom,248)){
                    glMatrixMode(mode);
                    return;
                }
                // Gadgets/256Black spans y=-16..240, unlike a normal menu.
                if(w==256 && h==256 && nearPx(left,0) && nearPx(right,320)
                    && nearPx(top,-16) && nearPx(bottom,240)){
                    wide[0]=p[0]*1.004f;
                    wide[12]=p[12]*1.004f;
                }
                if(w==128 && h==128 && nearPx(right-left,128) && nearPx(bottom-top,128)
                    && (nearPx(left,-32)||nearPx(right,352)) && (nearPx(top,-8)||nearPx(top,120))){
                    if(first>0 || std::any_of(it->second.pixels.begin(),it->second.pixels.end(),
                        [](uint32_t c){return (c>>24)==0;}))
                        extend=nearPx(left,-32)?-1:1;
                }
            }
            // Parallax layers are 4 tiles wide. A single tile may straddle both edges
            // at once. Only repeat scrolling layers, never scenery in the collision map.
            repeat=first==0 && count==4 && w==128 && (h==32||h==128) &&
                   nearPx(right-left,128)&&nearPx(bottom-top,h) && nearPx(m[12],0) && nearPx(m[13],0);
            bool stats=first==0 && w==128&&h==128&&nearPx(left,-16)&&nearPx(top,2)&&nearPx(right,80);
            bool life=first==0 && w==64&&h==32&&nearPx(left,0)&&nearPx(top,207);
            bool numbers=first<0 && w==512&&h==256&&nearPx(right,113)&&nearPx(bottom-top,32)&&
                (nearPx(top,-5)||nearPx(top,11)||nearPx(top,27)||nearPx(top,43));
            bool lives=first<0 && w==256&&h==128&&nearPx(top,217)&&nearPx(bottom,233)&&left>30&&right<80;
            if(stats||life||numbers||lives)wide[12]-=std::max(0.f,1.f-ratio-6.f*ratio/160.f);
        }
    }
    glLoadMatrixf(wide);
    draw();
    if(extend){
        // Continue the outer 32px of terrain with its native texture coordinates.
        // Restrict the extra draws to the margins outside the authored arena.
        GLint clip[4];glGetIntegerv(GL_SCISSOR_BOX,clip);
        bool clipped=glIsEnabled(GL_SCISSOR_TEST);
        glEnable(GL_SCISSOR_TEST);
        float half=160.f/ratio, span=(right-left)*.25f;
        float end=(extend<0?left:right)-160.f;
        for(int n=1;n<=8 && std::abs(end)<half;++n){
            float next=end+extend*span;
            auto px=[&](float x){return g_vp_x+int(std::lround((.5f+x/(2*half))*g_vp_w));};
            int a=std::max(g_vp_x,px(std::min(end,next)));
            int b=std::min(g_vp_x+g_vp_w,px(std::max(end,next)));
            int c=g_vp_y,d=c+g_vp_h;
            if(clipped){
                a=std::max(a,clip[0]); b=std::min(b,clip[0]+clip[2]);
                c=std::max(c,clip[1]); d=std::min(d,clip[1]+clip[3]);
            }
            if(b>a && d>c){
                glScissor(a,c,b-a,d-c);
                GLfloat tile[16];std::memcpy(tile,wide,sizeof(tile));
                tile[12]+=extend*n*span*ratio/160.f;
                glLoadMatrixf(tile);
                draw();
            }
            end=next;
        }
        glScissor(clip[0],clip[1],clip[2],clip[3]);
        if(!clipped)glDisable(GL_SCISSOR_TEST);
    }
    if(repeat){
        // Use the exact projected period to keep both ends aligned to the same pixel grid.
        float halfWidth=160.f/ratio, period=4.f*(right-left);
        for(int side:{-1,1}){
            float dx=side*period;
            if(right+dx<160.f-halfWidth-1.f || left+dx>160.f+halfWidth+1.f)continue;
            GLfloat copy[16];std::memcpy(copy,wide,sizeof(copy));
            copy[12]+=dx*ratio/160.f;
            glLoadMatrixf(copy);
            draw();
        }
    }
    if(panel){
        // Reflect only the side margins of full-screen artwork, keeping the center undistorted.
        // Fade overlays are part of the same pass so alpha and depth match the original.
        // A continuous blue fade needs a soft continuation, not a second copy of the characters.
        GLint original=0;
        glGetIntegerv(GL_TEXTURE_BINDING_2D,&original);
        auto found=sources.find(original);
        int ts=g_texcoord_ptr.size;
        bool soft=false;
        float u0=1,u1=0,v0=1,v1=0;
        if(found!=sources.end() && found->second.w==512 && found->second.h==256 &&
           first==0 && count==4 && ts==2 && uv.size()==8 && glIsEnabled(GL_TEXTURE_2D)){
            for(int j=0;j<8;j+=2){
                u0=std::min(u0,uv[j]);u1=std::max(u1,uv[j]);
                v0=std::min(v0,uv[j+1]);v1=std::max(v1,uv[j+1]);
            }
            const auto& pixels=found->second.pixels;
            int x=std::clamp(int(u0*512)+2,0,511);
            int variation=0,prev=-1;
            for(int y=4;y<236;y+=2){
                auto c=pixels[std::clamp(int(v0*256)+y,0,255)*512+x];
                int level=int((c>>8)&255);
                if(prev>=0)variation+=std::abs(level-prev);
                prev=level;
            }
            soft=variation<1200 && v1-v0>.8f && v0>=0 && v1<=1;
        }
        static GLuint gradient=0;
        if(soft){
            if(!gradient)glGenTextures(1,&gradient);
            glBindTexture(GL_TEXTURE_2D,gradient);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MIN_FILTER,GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_MAG_FILTER,GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D,GL_TEXTURE_WRAP_T,0x812F);
        }
        GLfloat edge[16];
        bool cull=glIsEnabled(GL_CULL_FACE);
        if(cull)glDisable(GL_CULL_FACE);
        for(int side:{-1,1}){
            std::memcpy(edge,wide,sizeof(edge));
            float boundary=(side<0?left:right)/160.f-1.f;
            for(int j=0;j<16;j+=4)edge[j]=-wide[j];
            edge[12]+=2*boundary*ratio;
            glLoadMatrixf(edge);
            if(soft){
                const auto& pixels=found->second.pixels;
                unsigned char colors[32*4];
                for(int row=0;row<32;++row){
                    int sums[4]={};
                    int mid=int((v0+(v1-v0)*(row+.5f)/32)*256);
                    for(int y=mid-8;y<=mid+8;++y)for(int x=1;x<=6;++x){
                        int col=side<0?int(u0*512)+x:int(u1*512)-x-1;
                        auto c=pixels[std::clamp(y,int(v0*256),std::min(255,int(v1*256)-1))*512+std::clamp(col,0,511)];
                        for(int j=0;j<4;++j)sums[j]+=(c>>(8*j))&255;
                    }
                    for(int j=0;j<4;++j)colors[row*4+j]=sums[j]/102;
                }
                glTexImage2D(GL_TEXTURE_2D,0,GL_RGBA,1,32,0,GL_RGBA,GL_UNSIGNED_BYTE,colors);
                float coords[8];
                for(int j=0;j<8;j+=2){coords[j]=.5f;coords[j+1]=(uv[j+1]-v0)/(v1-v0);}
                glTexCoordPointer(2,GL_FLOAT,0,coords);
                draw();
                glTexCoordPointer(2,GL_FLOAT,0,uv.data());
            }else draw();
        }
        if(soft)glBindTexture(GL_TEXTURE_2D,original);
        if(cull)glEnable(GL_CULL_FACE);
    }
    glLoadMatrixf(p);
    glMatrixMode(mode);
}

bool gles_handle_call(ArmCPU& cpu, const char* name) {
    if (!name) return false;

    if (std::strcmp(name, "eglSwapBuffers") == 0) {
        // Clear black borders if pillarboxed / letterboxed
        if (g_vp_x > 0 || g_vp_y > 0) {
            glViewport(0, 0, g_win_width, g_win_height);
            glEnable(GL_SCISSOR_TEST);
            glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
            if (g_vp_x > 0) {
                // Left pillar
                glScissor(0, 0, g_vp_x, g_win_height);
                glClear(GL_COLOR_BUFFER_BIT);
                // Right pillar
                glScissor(g_vp_x + g_vp_w, 0, g_win_width - (g_vp_x + g_vp_w), g_win_height);
                glClear(GL_COLOR_BUFFER_BIT);
            }
            if (g_vp_y > 0) {
                // Bottom letterbox
                glScissor(0, 0, g_win_width, g_vp_y);
                glClear(GL_COLOR_BUFFER_BIT);
                // Top letterbox
                glScissor(0, g_vp_y + g_vp_h, g_win_width, g_win_height - (g_vp_y + g_vp_h));
                glClear(GL_COLOR_BUFFER_BIT);
            }
            glDisable(GL_SCISSOR_TEST);
            glViewport(g_vp_x, g_vp_y, g_vp_w, g_vp_h);
        }
        spellingFrame=false;
        g_frame_swapped = true;
        cpu.r[0] = 1u; // EGL_TRUE
        return true;
    }
    if (std::strcmp(name, "glClear") == 0) {
        glClear(cpu.r[0]);
        return true;
    }
    if (std::strcmp(name, "glClearColorx") == 0) {
        glClearColor(fx_to_f(cpu.r[0]), fx_to_f(cpu.r[1]), fx_to_f(cpu.r[2]), fx_to_f(cpu.r[3]));
        return true;
    }
    if (std::strcmp(name, "glColor4x") == 0) {
        glColor4f(fx_to_f(cpu.r[0]), fx_to_f(cpu.r[1]), fx_to_f(cpu.r[2]), fx_to_f(cpu.r[3]));
        return true;
    }
    if (std::strcmp(name, "glEnable") == 0) {
        glEnable(cpu.r[0]);
        return true;
    }
    if (std::strcmp(name, "glDisable") == 0) {
        glDisable(cpu.r[0]);
        return true;
    }
    if (std::strcmp(name, "glEnableClientState") == 0) {
        uint32_t cap = cpu.r[0];
        if (cap == GL_VERTEX_ARRAY) g_vertex_ptr.enabled = true;
        else if (cap == GL_TEXTURE_COORD_ARRAY) g_texcoord_ptr.enabled = true;
        glEnableClientState(cap);
        return true;
    }
    if (std::strcmp(name, "glDisableClientState") == 0) {
        uint32_t cap = cpu.r[0];
        if (cap == GL_VERTEX_ARRAY) g_vertex_ptr.enabled = false;
        else if (cap == GL_TEXTURE_COORD_ARRAY) g_texcoord_ptr.enabled = false;
        glDisableClientState(cap);
        return true;
    }
    if (std::strcmp(name, "glBlendFunc") == 0) {
        glBlendFunc(cpu.r[0], cpu.r[1]);
        return true;
    }
    if (std::strcmp(name, "glAlphaFuncx") == 0) {
        glAlphaFunc(cpu.r[0], fx_to_f(cpu.r[1]));
        return true;
    }
    if (std::strcmp(name, "glDepthMask") == 0) {
        glDepthMask(cpu.r[0] ? GL_TRUE : GL_FALSE);
        return true;
    }
    if (std::strcmp(name, "glShadeModel") == 0) {
        glShadeModel(cpu.r[0]);
        return true;
    }
    if (std::strcmp(name, "glMatrixMode") == 0) {
        glMatrixMode(cpu.r[0]);
        return true;
    }
    if (std::strcmp(name, "glLoadIdentity") == 0) {
        glLoadIdentity();
        return true;
    }
    if (std::strcmp(name, "glLoadMatrixx") == 0) {
        uint32_t addr = cpu.r[0];
        float m[16];
        for (int i = 0; i < 16; ++i) {
            m[i] = fx_to_f(cpu.mem32(addr + i * 4u));
        }
        glLoadMatrixf(m);
        return true;
    }
    if (std::strcmp(name, "glOrthox") == 0) {
        uint32_t sp = cpu.r[13];
        double left   = fx_to_f(cpu.r[0]);
        double right  = fx_to_f(cpu.r[1]);
        double bottom = fx_to_f(cpu.r[2]);
        double top    = fx_to_f(cpu.r[3]);
        double zNear  = fx_to_f(cpu.mem32(sp + 0u));
        double zFar   = fx_to_f(cpu.mem32(sp + 4u));
        glOrtho(left, right, bottom, top, zNear, zFar);
        return true;
    }
    if (std::strcmp(name, "glFrustumx") == 0) {
        uint32_t sp = cpu.r[13];
        double left   = fx_to_f(cpu.r[0]);
        double right  = fx_to_f(cpu.r[1]);
        double bottom = fx_to_f(cpu.r[2]);
        double top    = fx_to_f(cpu.r[3]);
        double zNear  = fx_to_f(cpu.mem32(sp + 0u));
        double zFar   = fx_to_f(cpu.mem32(sp + 4u));
        glFrustum(left, right, bottom, top, zNear, zFar);
        return true;
    }
    if (std::strcmp(name, "glScissor") == 0) {
        int x = static_cast<int32_t>(cpu.r[0]);
        int y = static_cast<int32_t>(cpu.r[1]);
        int w = static_cast<int32_t>(cpu.r[2]);
        int h = static_cast<int32_t>(cpu.r[3]);
        // Scale from Didj 320x240 screen space into centered 4:3 viewport
        int sx = g_vp_x + (x * g_vp_w) / 320;
        int sy = g_vp_y + (y * g_vp_h) / 240;
        int sw = (w * g_vp_w + 319) / 320;
        int sh = (h * g_vp_h + 239) / 240;
        glScissor(sx, sy, sw, sh);
        return true;
    }
    if (std::strcmp(name, "glGenTextures") == 0) {
        int n = static_cast<int>(cpu.r[0]);
        uint32_t out_ptr = cpu.r[1];
        if (n > 0 && n <= 1024 && out_ptr != 0) {
            std::vector<GLuint> ids(n, 0);
            glGenTextures(n, ids.data());
            for (int i = 0; i < n; ++i) {
                cpu.write32(out_ptr + i * 4u, static_cast<uint32_t>(ids[i]));
            }
        }
        return true;
    }
    if (std::strcmp(name, "glDeleteTextures") == 0) {
        int n = static_cast<int>(cpu.r[0]);
        uint32_t in_ptr = cpu.r[1];
        if (n > 0 && n <= 1024 && in_ptr != 0) {
            std::vector<GLuint> ids(n, 0);
            for (int i = 0; i < n; ++i) {
                ids[i] = static_cast<GLuint>(cpu.mem32(in_ptr + i * 4u));
            }
            for(auto id:ids)releaseTexture(id);
            glDeleteTextures(n, ids.data());
        }
        return true;
    }
    if (std::strcmp(name, "glBindTexture") == 0) {
        glBindTexture(cpu.r[0], cpu.r[1]);

        return true;
    }
    if (std::strcmp(name, "glTexParameterx") == 0) {
        uint32_t target = cpu.r[0];
        uint32_t pname  = cpu.r[1];
        uint32_t param  = cpu.r[2];
        glTexParameteri(target, pname, static_cast<GLint>(param));
        return true;
    }
    if (std::strcmp(name, "glTexImage2D") == 0) {
        uint32_t sp     = cpu.r[13];
        uint32_t target = cpu.r[0];
        int level       = static_cast<int32_t>(cpu.r[1]);
        int width       = static_cast<int32_t>(cpu.r[3]);
        int height      = static_cast<int32_t>(cpu.mem32(sp + 0x0u));
        int border      = static_cast<int32_t>(cpu.mem32(sp + 0x4u));
        uint32_t format = cpu.mem32(sp + 0x8u);
        uint32_t type   = cpu.mem32(sp + 0xcu);
        uint32_t pixels = cpu.mem32(sp + 0x10u);

        if (width <= 0 || height <= 0 || width > 4096 || height > 4096) return true;
        if (level < 0) level = 0;

        const uint8_t* src = pixels ? (cpu.mem + (pixels & GUEST_MEM_MASK)) : nullptr;
        size_t num_px = static_cast<size_t>(width) * static_cast<size_t>(height);
        std::vector<uint8_t> rgba(num_px * 4u, 0);

        if (src) {
            if (type == GL_UNSIGNED_SHORT_5_6_5) {
                for (size_t i = 0; i < num_px; ++i) {
                    uint16_t v;
                    std::memcpy(&v, src + i * 2u, 2);
                    unpack_rgb565(v, &rgba[i * 4u]);
                }
            } else if (type == GL_UNSIGNED_SHORT_4_4_4_4) {
                for (size_t i = 0; i < num_px; ++i) {
                    uint16_t v;
                    std::memcpy(&v, src + i * 2u, 2);
                    unpack_rgba4444(v, &rgba[i * 4u]);
                }
            } else if (type == GL_UNSIGNED_SHORT_5_5_5_1) {
                for (size_t i = 0; i < num_px; ++i) {
                    uint16_t v;
                    std::memcpy(&v, src + i * 2u, 2);
                    unpack_rgb5a1(v, &rgba[i * 4u]);
                }
            } else if (type == GL_UNSIGNED_BYTE && format == GL_RGB) {
                for (size_t i = 0; i < num_px; ++i) {
                    rgba[i * 4u + 0] = src[i * 3u + 0];
                    rgba[i * 4u + 1] = src[i * 3u + 1];
                    rgba[i * 4u + 2] = src[i * 3u + 2];
                    rgba[i * 4u + 3] = 255u;
                }
            } else if (type == GL_UNSIGNED_BYTE && format == GL_RGBA) {
                std::memcpy(rgba.data(), src, num_px * 4u);
            } else if (type == GL_UNSIGNED_BYTE && (format == GL_ALPHA || format == GL_LUMINANCE)) {
                for (size_t i = 0; i < num_px; ++i) {
                    uint8_t v = src[i];
                    rgba[i * 4u + 0] = (format == GL_LUMINANCE) ? v : 255u;
                    rgba[i * 4u + 1] = (format == GL_LUMINANCE) ? v : 255u;
                    rgba[i * 4u + 2] = (format == GL_LUMINANCE) ? v : 255u;
                    rgba[i * 4u + 3] = (format == GL_ALPHA)     ? v : 255u;
                }
            }
        }

        uploadPixels(target,level,width,height,border,rgba);
        return true;
    }
    if (std::strcmp(name, "glCompressedTexImage2D") == 0) {
        uint32_t sp      = cpu.r[13];
        uint32_t target  = cpu.r[0];
        int level        = static_cast<int32_t>(cpu.r[1]);
        uint32_t intfmt  = cpu.r[2];
        int width        = static_cast<int32_t>(cpu.r[3]);
        int height       = static_cast<int32_t>(cpu.mem32(sp + 0x0u));
        int border       = static_cast<int32_t>(cpu.mem32(sp + 0x4u));
        uint32_t imgSize = cpu.mem32(sp + 0x8u);
        uint32_t dataPtr = cpu.mem32(sp + 0xcu);
        (void)imgSize;

        if (width <= 0 || height <= 0 || width > 4096 || height > 4096 || !dataPtr) return true;
        if (level < 0) level = 0;

        const uint8_t* src = cpu.mem + (dataPtr & GUEST_MEM_MASK);
        bool is_4bit = (intfmt >= GL_PALETTE4_RGB8_OES && intfmt <= GL_PALETTE4_RGB5_A1_OES);
        int pal_entries = is_4bit ? 16 : 256;

        uint8_t palette[256][4];
        std::memset(palette, 0, sizeof(palette));
        size_t pal_bytes = 0;

        switch (intfmt) {
            case GL_PALETTE4_RGB8_OES:
            case GL_PALETTE8_RGB8_OES:
                for (int i = 0; i < pal_entries; ++i) {
                    palette[i][0] = src[i * 3 + 0];
                    palette[i][1] = src[i * 3 + 1];
                    palette[i][2] = src[i * 3 + 2];
                    palette[i][3] = 255u;
                }
                pal_bytes = static_cast<size_t>(pal_entries) * 3u;
                break;
            case GL_PALETTE4_RGBA8_OES:
            case GL_PALETTE8_RGBA8_OES:
                for (int i = 0; i < pal_entries; ++i) {
                    palette[i][0] = src[i * 4 + 0];
                    palette[i][1] = src[i * 4 + 1];
                    palette[i][2] = src[i * 4 + 2];
                    palette[i][3] = src[i * 4 + 3];
                }
                pal_bytes = static_cast<size_t>(pal_entries) * 4u;
                break;
            case GL_PALETTE4_R5_G6_B5_OES:
            case GL_PALETTE8_R5_G6_B5_OES:
                for (int i = 0; i < pal_entries; ++i) {
                    uint16_t v;
                    std::memcpy(&v, src + i * 2, 2);
                    unpack_rgb565(v, palette[i]);
                }
                pal_bytes = static_cast<size_t>(pal_entries) * 2u;
                break;
            case GL_PALETTE4_RGBA4_OES:
            case GL_PALETTE8_RGBA4_OES:
                for (int i = 0; i < pal_entries; ++i) {
                    uint16_t v;
                    std::memcpy(&v, src + i * 2, 2);
                    unpack_rgba4444(v, palette[i]);
                }
                pal_bytes = static_cast<size_t>(pal_entries) * 2u;
                break;
            case GL_PALETTE4_RGB5_A1_OES:
            case GL_PALETTE8_RGB5_A1_OES:
                for (int i = 0; i < pal_entries; ++i) {
                    uint16_t v;
                    std::memcpy(&v, src + i * 2, 2);
                    unpack_rgb5a1(v, palette[i]);
                }
                pal_bytes = static_cast<size_t>(pal_entries) * 2u;
                break;
            default:
                return true;
        }

        const uint8_t* indices = src + pal_bytes;
        size_t num_px = static_cast<size_t>(width) * static_cast<size_t>(height);
        std::vector<uint8_t> rgba(num_px * 4u, 0);

        if (is_4bit) {
            for (size_t i = 0; i < num_px; ++i) {
                uint8_t b = indices[i >> 1];
                uint8_t idx = (i & 1u) ? (b & 0x0Fu) : ((b >> 4) & 0x0Fu);
                std::memcpy(&rgba[i * 4u], palette[idx], 4);
            }
        } else {
            for (size_t i = 0; i < num_px; ++i) {
                uint8_t idx = indices[i];
                std::memcpy(&rgba[i * 4u], palette[idx], 4);
            }
        }

        uploadPixels(target,level,width,height,border,rgba);
        return true;
    }
    if (std::strcmp(name, "glGenBuffers") == 0) {
        int n = static_cast<int>(cpu.r[0]);
        uint32_t out_ptr = cpu.r[1];
        if (n > 0 && n <= 4096 && out_ptr != 0) {
            for (int i = 0; i < n; ++i) {
                uint32_t id = g_next_buf_id++;
                g_buffers[id] = {};
                cpu.write32(out_ptr + i * 4u, id);
            }
        }
        return true;
    }
    if (std::strcmp(name, "glDeleteBuffers") == 0) {
        int n = static_cast<int>(cpu.r[0]);
        uint32_t in_ptr = cpu.r[1];
        if (n > 0 && n <= 4096 && in_ptr != 0) {
            for (int i = 0; i < n; ++i) {
                uint32_t id = cpu.mem32(in_ptr + i * 4u);
                g_buffers.erase(id);
                if (g_bound_array_buffer == id) g_bound_array_buffer = 0;
                if (g_bound_element_buffer == id) g_bound_element_buffer = 0;
            }
        }
        return true;
    }
    if (std::strcmp(name, "glBindBuffer") == 0) {
        uint32_t target = cpu.r[0];
        uint32_t id     = cpu.r[1];
        if (target == GL_ARRAY_BUFFER_OES) {
            g_bound_array_buffer = id;
        } else if (target == GL_ELEMENT_ARRAY_BUFFER_OES) {
            g_bound_element_buffer = id;
        }
        return true;
    }
    if (std::strcmp(name, "glBufferData") == 0) {
        uint32_t target = cpu.r[0];
        uint32_t size   = cpu.r[1];
        uint32_t data   = cpu.r[2];
        uint32_t id = (target == GL_ARRAY_BUFFER_OES) ? g_bound_array_buffer :
                      (target == GL_ELEMENT_ARRAY_BUFFER_OES) ? g_bound_element_buffer : 0;
        if (id != 0 && size <= 16u * 1024u * 1024u) {
            auto& vec = g_buffers[id];
            vec.resize(size);
            if (data != 0 && size > 0) {
                std::memcpy(vec.data(), cpu.mem + (data & GUEST_MEM_MASK), size);
            }
        }
        return true;
    }
    if (std::strcmp(name, "glVertexPointer") == 0) {
        g_vertex_ptr.size   = static_cast<int>(cpu.r[0]);
        g_vertex_ptr.type   = cpu.r[1];
        g_vertex_ptr.stride = static_cast<int>(cpu.r[2]);
        g_vertex_ptr.ptr    = cpu.r[3];
        g_vertex_ptr.vbo_id = g_bound_array_buffer;
        return true;
    }
    if (std::strcmp(name, "glTexCoordPointer") == 0) {
        g_texcoord_ptr.size   = static_cast<int>(cpu.r[0]);
        g_texcoord_ptr.type   = cpu.r[1];
        g_texcoord_ptr.stride = static_cast<int>(cpu.r[2]);
        g_texcoord_ptr.ptr    = cpu.r[3];
        g_texcoord_ptr.vbo_id = g_bound_array_buffer;
        return true;
    }
    if (std::strcmp(name, "glDrawArrays") == 0) {
        uint32_t mode  = cpu.r[0];
        int first      = static_cast<int>(cpu.r[1]);
        int count      = static_cast<int>(cpu.r[2]);
        if (count <= 0 || first < 0) return true;

        uint32_t max_idx = static_cast<uint32_t>(first + count - 1);
        std::vector<float> vbuf, tbuf;
        if (g_vertex_ptr.enabled) {
            build_float_stream(cpu, g_vertex_ptr, max_idx, vbuf);
            glVertexPointer(g_vertex_ptr.size, GL_FLOAT, 0, vbuf.data());
        }
        if (g_texcoord_ptr.enabled) {
            build_float_stream(cpu, g_texcoord_ptr, max_idx, tbuf);
            glTexCoordPointer(g_texcoord_ptr.size, GL_FLOAT, 0, tbuf.data());
        }
        drawScene(vbuf,tbuf,count,first,[&](){glDrawArrays(mode, first, count);});
        return true;
    }
    if (std::strcmp(name, "glDrawElements") == 0) {
        uint32_t mode    = cpu.r[0];
        int count        = static_cast<int>(cpu.r[1]);
        uint32_t type    = cpu.r[2];
        uint32_t indices = cpu.r[3];
        if (count <= 0) return true;

        const uint8_t* idx_base = nullptr;
        size_t idx_max_bytes = 0;
        if (g_bound_element_buffer != 0) {
            auto it = g_buffers.find(g_bound_element_buffer);
            if (it == g_buffers.end() || indices >= it->second.size()) return true;
            idx_base = it->second.data() + indices;
            idx_max_bytes = it->second.size() - indices;
        } else {
            if (indices == 0) return true;
            uint32_t off = indices & GUEST_MEM_MASK;
            idx_base = cpu.mem + off;
            idx_max_bytes = GUEST_MEM_SIZE - off;
        }

        uint32_t max_idx = 0;
        if (type == GL_UNSIGNED_SHORT) {
            if (static_cast<size_t>(count) * 2u > idx_max_bytes) return true;
            for (int i = 0; i < count; ++i) {
                uint16_t v;
                std::memcpy(&v, idx_base + i * 2, 2);
                if (v > max_idx) max_idx = v;
            }
        } else if (type == GL_UNSIGNED_BYTE) {
            if (static_cast<size_t>(count) > idx_max_bytes) return true;
            for (int i = 0; i < count; ++i) {
                uint8_t v = idx_base[i];
                if (v > max_idx) max_idx = v;
            }
        } else {
            return true;
        }

        std::vector<float> vbuf, tbuf;
        if (g_vertex_ptr.enabled) {
            build_float_stream(cpu, g_vertex_ptr, max_idx, vbuf);
            glVertexPointer(g_vertex_ptr.size, GL_FLOAT, 0, vbuf.data());
        }
        if (g_texcoord_ptr.enabled) {
            build_float_stream(cpu, g_texcoord_ptr, max_idx, tbuf);
            glTexCoordPointer(g_texcoord_ptr.size, GL_FLOAT, 0, tbuf.data());
        }
        drawScene(vbuf,tbuf,count,-1,[&](){glDrawElements(mode, count, type, idx_base);});
        return true;
    }

    return false;
}

// Extra world pixels needed on either side of the 320x240 viewport.
unsigned wideMargin(){
    if(!screenConfig.fill || g_vp_h<=0 || g_vp_w*3<=g_vp_h*4)return 0;
    return std::min(200,(120*g_vp_w+g_vp_h-1)/g_vp_h-160+2);
}

