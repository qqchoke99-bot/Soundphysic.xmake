#include "sprz/AcousticPermission.hpp"
#include <cassert>
#include <cstdio>
int main() {
    sprz::audio::AcousticPermission gate;
    for (int i=0; i<100; ++i) assert(gate.step(false,i*.01,.01f)==0);
    assert(gate.step(true,1,.01f)>0);
    for (int i=1;i<100;++i) gate.step(true,1+i*.01,.01f);
    assert(gate.output>.99f);
    assert(gate.step(false,2.1,.01f)>.99f); // tail remains audible, no new permission
    for (int i=0;i<400;++i) gate.step(false,5+i*.01,.01f);
    assert(gate.output==0);
    assert(gate.step(true,10,.01f)>0); // re-entry
    sprz::audio::AcousticPermission fresh;
    assert(fresh.step(false,10,.01f)==0); // no inherited permission
    std::puts("Acoustic permission: default silent, attack, bounded tail, fade to zero, re-entry, fresh reset PASS");
}
