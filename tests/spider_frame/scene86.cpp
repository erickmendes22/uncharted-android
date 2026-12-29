// SPDX-License-Identifier: GPL-2.0-or-later
// Discrete event sensitivity test, never an Android FPS measurement.
// The ordering model uses the real split budget and queue readiness policy.
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <vector>
#include "video_core/renderer_vulkan/vk_scene_submit.h"
#include "video_core/renderer_vulkan/vk_readback_overlap.h"
using namespace Vulkan;
using namespace std::chrono;
using T=SceneSubmit::Clock::time_point;
T stamp(double ms){return T{}+nanoseconds((long long)(ms*1e6));}
struct Result{double wait, host; int early;};
struct Input{int n, interval;double cpu, prefix, eop, exponent, cost, outstanding;};
Result run(Input a,double gpu,bool change) {
    SceneSubmit policy;
    policy.SceneReadback();
    for(int i=0;i<a.n;i++)policy.DrawRecorded();
    policy.SceneReadback();
    policy.Submitted(stamp(0));
    unsigned pressure=0;
    for(int i=0;i<6;i++)pressure=SceneSubmit::Pressure(pressure,5890);
    double host=0,done=a.outstanding,prev=0,worker=0,wait=0;
    std::vector<double> queue;
    if(done>0)queue.push_back(done);
    int early=0,publications=0;
    for(int i=1;i<=a.n;i++){
        host+=a.cpu/a.n;
        policy.DrawRecorded();
        bool eop=i==a.n || i==int(a.n*a.eop);
        bool dispatch=i==int(a.n*a.prefix);
        bool graphics=change&&i%a.interval==0&&!dispatch&&!eop;
        if(!graphics&&!dispatch&&!eop)continue;
        auto ready=[&](bool allow){
            auto completed=std::upper_bound(queue.begin(),queue.end(),host)-queue.begin();
            return ReadbackOverlap::CanQueuePrefix(queue.size()+1,completed,allow);
        };
        if(graphics) {
            if(!policy.TryGraphics(stamp(host),pressure,[&]{return ready(policy.FirstPrefix());})) continue;
            ++early;
        } else if(!eop) {
            if(!policy.CanTry(stamp(host))||!ready(true))continue;
            policy.Split();
        }
        host+=a.cost;
        policy.Submitted(stamp(host));
        double frac=std::pow(double(i)/a.n,a.exponent);
        done=std::max(host,done)+gpu*(frac-prev);
        prev=frac;
        queue.push_back(done);
        if(eop){
            ++publications;
            wait+=std::max(0.,done-std::max(host,worker));
            worker=done;
        }
    }
    assert(publications==2&&prev==1&&early<=2);
    return {wait,host,early};
}
bool trial(int gain, bool spike=false, bool drift=false) {
    SceneTrial ctrl;
    T now{};
    bool enabled=ctrl.Next(599,2588,8,now);
    for(unsigned i=0;i<144;i++){
        now+=microseconds(27800-(enabled?gain:0)+(i==60&&spike?12000:0));
        enabled=ctrl.Next(600+i,enabled&&drift?2460:2588,8,now);
    }
    bool accepted=enabled;
    for(unsigned i=0;i<4;i++){
        now+=milliseconds(35);
        enabled=ctrl.Next(744+i,2588,8,now);
    }
    assert(!enabled);
    return accepted;
}
int main(){
    assert(!trial(3999) && trial(4000) && !trial(6000,true) && !trial(5000,false,true));
    assert(!trial(0) && !trial(-5000));
    puts("SCENE86 guard: gain floor, tail, load drift, runtime rollback PASS");
    SceneSubmit p;
    assert(!p.GraphicsWindow(8));
    p.SceneReadback();
    for(int i=0;i<1499;i++)p.DrawRecorded();
    p.SceneReadback();
    assert(!p.GraphicsWindow(8));
    for(int i=0;i<2251;i++)p.DrawRecorded();
    p.SceneReadback();p.Submitted(stamp(0));
    assert(!p.GraphicsWindow(3));
    for(int i=0;i<250;i++)p.DrawRecorded();
    assert(!p.TryGraphics(stamp(2),8,[]{return false;}));
    assert(p.CanTry(stamp(2)));
    assert(SceneSubmit::Pressure(8,100)==6 && SceneSubmit::Pressure(0,4000)==1);
    // 2587.5 draws, 13.94 ms DrawRec including 1.878 idle. Reference
    // worker wait 11.78 ms, 2 publications, ~1 progressive submit.
    // The log has no GPU pass durations or dependency timestamps.
    // Fit reference service only, keep it identical across each pair.
    std::vector<double> delta[3];
    for(int interval:{48,128,256})
    for(double prefix:{.15,.30,.45,.60,.75,.90})
    for(double eop:{.35,.55,.80})
    for(double shape:{.65,1.,1.65})
    for(double cost:{.04,.12,.24})
    for(double busy:{0.,3.,6.}){
        Input a{2588,interval,12.062,prefix,eop,shape,cost,busy};
        double lo=0,hi=40;
        for(int i=0;i<26;i++){
            double mid=(lo+hi)/2;
            if(run(a,mid,false).wait<11.78)lo=mid;else hi=mid;
        }
        auto ref=run(a,hi,false),alt=run(a,hi,true);
        assert(std::abs(ref.wait-11.78)<.001);
        for(int k=0;k<3;k++) {
            // Independent render floor 20.58 running + 0.93 runnable.
            // Even full exposure cannot recover more than 6.29 ms.
            double gain=(ref.wait-alt.wait)*(.5*k)+ref.host-alt.host;
            delta[k].push_back(27.8-std::max(21.51,27.8-gain));
        }
    }
    for(int k=0;k<3;k++){
        auto& v=delta[k];std::sort(v.begin(),v.end());
        printf("SCENE86 sensitivity only exposure=%d%% cases=%zu p10=%.3f median=%.3f p90=%.3f ms reaches4=%td regressions=%td\n",
            50*k,v.size(),v[v.size()/10],v[v.size()/2],v[v.size()*9/10],
            v.end()-std::lower_bound(v.begin(),v.end(),4.),std::lower_bound(v.begin(),v.end(),-.001)-v.begin());
    }
}
