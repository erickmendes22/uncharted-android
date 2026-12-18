// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise actual touch routing and held-stick behavior without an Android device/GPU.
#include <cassert>
#include <cstdio>
#include "imgui.h"
#include "bbport_settings.h"
#include "bbport_touchpad.h"
#include "bbport_overlay_android.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"

static int last_sticks[4];
static uint32_t last_buttons;
extern "C" void runtime_touch_pad(uint32_t buttons,const int sticks[4],uint8_t,uint8_t) {
    last_buttons=buttons;
    for(int i=0;i<4;++i)last_sticks[i]=sticks[i];
}
extern "C" int runtime_gamepad_connected(){return 0;}
extern "C" void runtime_restart(){}
extern "C" void runtime_mobile_action(int){}
unsigned BbDisplayRefreshHz(){return 120;}

static void frame(float w=1920,float h=1080){ImGui::GetIO().DisplaySize=ImVec2(w,h);ImGui::NewFrame();BbOverlay::TouchPadFrame(w,h);BbOverlay::AndroidMenuButton(1);ImGui::Render();}
static SDL_Event finger(Uint32 type,float x,float y){
    SDL_Event e{};e.type=type;e.tfinger.fingerID=42;e.tfinger.x=x;e.tfinger.y=y;return e;
}
int main(){
    ImGui::CreateContext();auto& io=ImGui::GetIO();io.IniFilename=nullptr;io.DisplaySize=ImVec2(1920,1080);io.DeltaTime=1.f/60;
    io.Fonts->AddFontDefault();assert(BbOverlay::InitEldenTouchArt());
    unsigned char* pixels;int w,h;io.Fonts->GetTexDataAsRGBA32(&pixels,&w,&h);
    auto& settings=BbSettings::Get();settings.touch_pad=0;frame();
    // The dedicated menu must remain usable when gamepad controls are hidden.
    auto e=finger(SDL_EVENT_FINGER_DOWN,(BbOverlay::TouchPadMenuRect(1920,1080).left+BbOverlay::TouchPadMenuRect(1920,1080).right)*.5f/1920,.055f);
    assert(BbOverlay::AndroidTouch(e,false)==BbOverlay::TouchAction::Open);
    settings.touch_pad=1;settings.touch_mobile=false;settings.touch_pad_look=1;frame();
    // Unlabelled right-side space is an analog: holding still must keep turning.
    e=finger(SDL_EVENT_FINGER_DOWN,.64f,.65f);assert(BbOverlay::TouchPadEvent(e));
    e=finger(SDL_EVENT_FINGER_MOTION,.68f,.65f);assert(BbOverlay::TouchPadEvent(e));frame();
    assert(last_sticks[2]>128 && last_sticks[3]==128);const int held=last_sticks[2];
    frame();assert(last_sticks[2]==held);
    // Opening the menu releases the virtual pad (same reset as SetOpen).
    BbOverlay::TouchPadReset();assert(last_sticks[2]==-1);
    // Left and right analogs must stay independent.
    e=finger(SDL_EVENT_FINGER_DOWN,.35f,.72f);BbOverlay::TouchPadEvent(e);
    e=finger(SDL_EVENT_FINGER_MOTION,.38f,.72f);BbOverlay::TouchPadEvent(e);frame();
    assert(last_sticks[0]>128 && last_sticks[2]==-1);
    BbOverlay::TouchPadReset();
    settings.elden_ring=true;
    settings.touch_mobile=true; // ignore a stale setting from a previous install
    settings.touch_pad_scale=1;
    assert(!settings.er_classic);
    for(bool classic:{false,true}) {
    settings.er_classic=classic;
    BbSettings::Save();
    settings.er_classic=!classic;
    BbSettings::Load();
    assert(settings.er_classic==classic);
    settings.touch_pad=1;
    for (auto size:{ImVec2(1920,1080), ImVec2(2400,1080), ImVec2(1920,1200)}) {
        frame(size.x,size.y);
        const auto fixed=BbTouchLayout::Build(size.x,size.y,1,{},!classic);
        const uint32_t ids[]={0x1000,0x2000,0x4000,0x8000,0x100,0x400,0x200,0x800,0x100000,8,2,4,16,64,128,32};
        for(unsigned k=0;k<16;k++){
            const auto c=fixed.slots[k];
            assert(BbOverlay::TouchPadEvent(finger(SDL_EVENT_FINGER_DOWN,c.x/size.x,c.y/size.y)));
            frame(size.x,size.y);
            assert(last_buttons==ids[k]);
            BbOverlay::TouchPadReset();
        }
        auto touch=[&](Uint32 type,int side,float delta,int id) {
            auto c=fixed.slots[16+side];
            auto event=finger(type,(c.x+delta*c.w)/size.x,c.y/size.y);
            event.tfinger.fingerID=id;
            return BbOverlay::TouchPadEvent(event);
        };
        assert(!BbOverlay::TouchPadEvent(finger(SDL_EVENT_FINGER_DOWN,.5f,.55f)));
        assert(touch(SDL_EVENT_FINGER_DOWN,0,.25f,100));
        assert(touch(SDL_EVENT_FINGER_DOWN,1,-.25f,101));
        assert(!touch(SDL_EVENT_FINGER_DOWN,1,.25f,102));
        frame(size.x,size.y);
        assert(last_sticks[0]>180 && last_sticks[2]<75);
        assert(touch(SDL_EVENT_FINGER_MOTION,1,2,101));
        frame(size.x,size.y);
        assert(last_sticks[2]==255);
        assert(touch(SDL_EVENT_FINGER_UP,0,0,100));
        frame(size.x,size.y);
        assert(last_sticks[0]==-1 && last_sticks[2]==255);
        assert(touch(SDL_EVENT_FINGER_CANCELED,1,0,101));
        frame(size.x,size.y);
        assert(last_sticks[2]==-1);
    }
    bool menuOpen=true;ImGui::NewFrame();BbOverlay::AndroidMenu(1,16.6f,menuOpen);ImGui::Render();
    }
    for (auto size : {ImVec2(1280,720),ImVec2(2400,1080),ImVec2(3200,1440)}) {
        io.DisplaySize=size;
        const float scale=size.y/1080.f;
        ImGui::GetStyle().FontScaleMain=scale;
        bool open=true;
        ImGui::NewFrame();BbOverlay::AndroidMenu(scale,19.f,open);ImGui::Render();
        assert(open);
        using A=BbOverlay::TouchAction;
        assert(BbOverlay::AndroidTouch(finger(SDL_EVENT_FINGER_DOWN,.8f,.4f),true)==A::None);
        auto other=finger(SDL_EVENT_FINGER_DOWN,.1f,.4f);other.tfinger.fingerID=43;
        assert(BbOverlay::AndroidTouch(other,true)==A::None);
        other.type=SDL_EVENT_FINGER_UP;
        assert(BbOverlay::AndroidTouch(other,true)==A::None);
        assert(BbOverlay::AndroidTouch(finger(SDL_EVENT_FINGER_UP,.8f,.4f),true)==A::None);
        BbOverlay::AndroidTouch(finger(SDL_EVENT_FINGER_DOWN,.1f,.4f),true);
        assert(BbOverlay::AndroidTouch(finger(SDL_EVENT_FINGER_UP,.1f,.4f),true)==A::Close);
    }
    ImGui::GetStyle().FontScaleMain=1.f;
    settings.elden_ring=false;
    // Re-layout at phone/tablet landscape sizes: hit targets follow what is drawn.
    settings.touch_pad_scale=1;
    for(const auto size:{ImVec2(1920,1080),ImVec2(2400,1080),ImVec2(1920,1200)}) {
        frame(size.x,size.y);
        const auto layout=BbTouchLayout::Build(size.x,size.y,settings.touch_pad_scale.load());
        e=finger(SDL_EVENT_FINGER_DOWN,layout.slots[7].x/size.x,layout.slots[7].y/size.y);
        BbOverlay::TouchPadEvent(e);frame(size.x,size.y);assert(last_buttons&0x800); // R1
        BbOverlay::TouchPadReset();
        e=finger(SDL_EVENT_FINGER_DOWN,layout.slots[12].x/size.x,layout.slots[12].y/size.y);
        BbOverlay::TouchPadEvent(e);frame(size.x,size.y);assert(last_buttons&0x10); // D-pad up
        BbOverlay::TouchPadReset();
        frame(size.x,size.y);
        bool green=false,blue=false,red=false,purple=false;
        for(const auto* list:ImGui::GetDrawData()->CmdLists)for(const auto& v:list->VtxBuffer) {
            const auto rgb=v.col&0xFFFFFF;
            green|=rgb==(IM_COL32(133,211,181,255)&0xFFFFFF);
            blue|=rgb==(IM_COL32(142,168,255,255)&0xFFFFFF);
            red|=rgb==(IM_COL32(235,128,145,255)&0xFFFFFF);
            purple|=rgb==(IM_COL32(210,153,214,255)&0xFFFFFF);
        }
        assert(green && blue && red && purple);
    }
    frame();
    // Draw the actual Android panel with each HUD mode, including its child/footer.
    for(int mode=0;mode<3;++mode){settings.hud_mode=mode;bool open=true;ImGui::NewFrame();BbOverlay::AndroidMenu(1,16.6f,open);ImGui::Render();}
    // The capture request is shared with the menu and must reject a duplicate
    // before the video/GPU thread consumes it.
    assert(!Vulkan::FrameCapture::Active());
    assert(Vulkan::FrameCapture::Request());
    assert(!Vulkan::FrameCapture::Request());
    ImGui::DestroyContext();std::puts("Android touch/menu: PASS (menu hidden-pad access, held analog, independent sticks, panel layout)");
}
