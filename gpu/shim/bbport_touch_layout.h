// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
namespace BbTouchLayout {
struct Rect {float left=0,top=0,right=0,bottom=0;};
struct Slot {
    float x=0,y=0,w=0,h=0;bool circle=false;
    Rect Bounds() const{return {x-w*.5f,y-h*.5f,x+w*.5f,y+h*.5f};}
};
inline bool Intersects(Rect a,Rect b){return a.right>b.left && b.right>a.left && a.bottom>b.top && b.bottom>a.top;}
inline bool Overlaps(const Slot& a,const Slot& b) {
    if(!Intersects(a.Bounds(),b.Bounds()))return false;
    if(a.circle && b.circle){float dx=a.x-b.x,dy=a.y-b.y,r=(a.w+b.w)*.5f;return dx*dx+dy*dy<r*r;}
    if(a.circle || b.circle){const auto& c=a.circle?a:b;const auto r=(a.circle?b:a).Bounds();
        float dx=c.x-std::clamp(c.x,r.left,r.right),dy=c.y-std::clamp(c.y,r.top,r.bottom);return dx*dx+dy*dy<c.w*c.w*.25f;}
    return true;
}
// Indices 0..11 match PS controls; 12..15 D-pad up/down/left/right;
// 16/17 floating analog hints; 18 is the dedicated app-menu button.
struct Layout {std::array<Slot,19> slots{};float scale=1;};
inline bool Valid(const Layout& l,float w,float h,Rect hud={}) {
    const bool reserved=hud.right>hud.left && hud.bottom>hud.top;
    for(size_t i=0;i<l.slots.size();++i){const auto b=l.slots[i].Bounds();
        if(b.left<0 || b.top<0 || b.right>w || b.bottom>h)return false;
        if(reserved && Overlaps(l.slots[i],{(hud.left+hud.right)*.5f,(hud.top+hud.bottom)*.5f,hud.right-hud.left,hud.bottom-hud.top,false}))return false;
        for(size_t j=0;j<i;++j)if(Overlaps(l.slots[i],l.slots[j]))return false;
    }
    return true;
}
inline Layout Build(float width,float height,float requested,Rect hud={},bool custom=false) {
    const float aspect=width/height;
    Rect r{hud.left/height,hud.top/height,hud.right/height,hud.bottom/height};
    Layout result;
    for(float s=std::clamp(requested,.6f,1.6f);s>=.39f;s-=.025f){
        Layout l;l.scale=s;
        auto& a=l.slots;
        // Keep the action clusters within thumb reach on ultrawide phones.
        const float inset=std::clamp(.39f-.08f*(aspect-1.78f),.31f,.41f);
        const float stick=inset+.215f+.10f*std::max(s-1.f,0.f),y=.61f,arm=.106f*s;
        auto circle=[&](int i,float x,float yy,float diameter){a[i]={x,yy,diameter*s,diameter*s,true};};
        circle(0,aspect-inset,y-arm,.120f);circle(1,aspect-inset+arm,y,.120f);
        circle(2,aspect-inset,y+arm,.120f);circle(3,aspect-inset-arm,y,.120f);
        const float shoulder=.18f+.035f*std::max(s-1.f,0.f);
        a[4]={.325f,shoulder,.158f*s,.080f*s,false};a[5]={.325f+.18f*s,shoulder,.158f*s,.080f*s,false};
        a[6]={aspect-.325f,shoulder,.158f*s,.080f*s,false};a[7]={aspect-.325f-.18f*s,shoulder,.158f*s,.080f*s,false};
        a[8]={aspect*.5f-.20f*s,.055f,.17f*s,.066f*s,false};
        a[9]={aspect*.5f,.055f,.085f*s,.066f*s,false};
        a[18]={aspect*.5f+.16f*s,.055f,.11f*s,.06f*s,false};
        circle(10,stick+.124f*s+.022f,.84f,.084f);circle(11,aspect-stick-.124f*s-.022f,.84f,.084f);
        circle(12,inset,y-arm,.106f);circle(13,inset,y+arm,.106f);
        circle(14,inset-arm,y,.106f);circle(15,inset+arm,y,.106f);
        circle(16,stick,.84f,.164f);circle(17,aspect-stick,.84f,.164f);
        if (custom) {
            // A1, in 2048 x 926 design coordinates. Anchor each hand to its edge.
            const float unit=1.f/926;
            auto key=[&](int i,float x,float y,float radius){
                circle(i,x>1024 ? aspect-(2048-x)*unit : x*unit,y*unit,2*radius*unit);
            };
            key(0,1557,316,65); key(1,1683,441,71); key(2,1557,566,65); key(3,1431,441,65);
            key(4,1687,215,72); key(5,1880,218,78); key(6,1640,788,72); key(7,1832,751,83);
            key(10,444,690,55); key(11,1700,607,62);
            key(12,464,284,54); key(13,464,506,54); key(14,353,395,54); key(15,575,395,54);
            key(16,267,703,99); key(17,1448,766,99);
            for (int i=0;i<3;++i)
                a[i==2?18:8+i]={(565+140*i)*unit,62*unit,118*s*unit,70*s*unit,false};
            if (r.right>r.left && r.bottom>r.top) {
                const bool onLeft=(r.left+r.right)<aspect;
                if (r.top<.25f && onLeft) {
                    const float dx=std::max(0.f,r.right+.012f-a[8].Bounds().left);
                    for(int i:{8,9,18})a[i].x+=dx;
                }
                // Compress the affected hand into the free vertical space, keeping
                // all hit targets in sync with their artwork.
                for(int i:{0,1,2,3,4,5,6,7,10,11,12,13,14,15,16,17}){
                    const bool left=i==10 || (i>=12 && i<=16);
                    if(left!=onLeft)continue;
                    if(r.top<.25f && r.bottom>.14f) {
                        const float top=r.bottom+.012f;
                        a[i].y=top+(a[i].y-.14f)*(.95f-top)/.81f;
                    } else if(r.bottom>.75f && r.top<.95f) {
                        a[i].y=.14f+(a[i].y-.14f)*(r.top-.155f)/.81f;
                    }
                }
            }
        }
        if(!custom && r.right>r.left && r.bottom>r.top) {
            Slot obstacle{(r.left+r.right)*.5f,(r.top+r.bottom)*.5f,r.right-r.left,r.bottom-r.top,false};
            if(r.top<.25f) {
                // Keep the central actions in their own row, moving the whole row
                // horizontally when a large corner HUD reaches it.
                bool central=false;for(int i:{8,9,18})central|=Overlaps(a[i],obstacle);
                if(central){const float dx=(r.left+r.right)<aspect ? r.right+.018f-a[8].Bounds().left : r.left-.018f-a[18].Bounds().right;
                    for(int i:{8,9,18})a[i].x+=dx;}
                for(int i:{4,5,6,7})if(Overlaps(a[i],obstacle))a[i].y=r.bottom+.018f+a[i].h*.5f;
            } else if(r.bottom>.75f) {
                for(int side=0;side<2;++side){
                    const int left[]={10,12,13,14,15,16},right[]={0,1,2,3,11,17};const int* group=side?right:left;
                    bool hit=false;float bottom=0;for(int j=0;j<6;++j){hit|=Overlaps(a[group[j]],obstacle);bottom=std::max(bottom,a[group[j]].Bounds().bottom);}
                    if(hit)for(int j=0;j<6;++j)a[group[j]].y-=bottom-r.top+.018f;
                }
            }
        }
        for(auto& slot:a){slot.x*=height;slot.y*=height;slot.w*=height;slot.h*=height;}
        result=l;
        if(Valid(l,width,height,hud))return l;
    }
    return custom ? Build(width,height,requested,hud,false) : result;
}
// Menu and pad are drawn on the same thread. No pointer to this storage
// is published to the input thread.
struct LayoutCache {
    float width{}, height{}, scale{};
    Rect reserved{};
    bool themed{}, valid{};
    Layout value{};
    const Layout& Get(float w,float h,float s,Rect r,bool custom) {
        if (!valid || width!=w || height!=h || scale!=s || themed!=custom ||
            reserved.left!=r.left || reserved.top!=r.top ||
            reserved.right!=r.right || reserved.bottom!=r.bottom) {
            value=Build(w,h,s,r,custom);
            width=w; height=h; scale=s; reserved=r; themed=custom; valid=true;
        }
        return value;
    }
};
} // namespace BbTouchLayout
