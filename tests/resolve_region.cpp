#include "../runtime/gpu/d3d11/resolve_region.h"
#include <array>
#include <cassert>
#include <cstdio>
int main() {
    using lc::gpu::placeResolveRegion;
    // The observed bus distortion rectangle must stay at x=160, not x=0.
    auto bus = placeResolveRegion(160,0,1280,704,0,0,1280,720);
    assert(bus.destinationX==160 && bus.destinationY==0 && bus.right==1280 && bus.bottom==704);
    // Two disjoint partial copies: image values encode their original positions.
    // Both untouched borders and each region's sampling coordinates must survive.
    std::array<int,64> image; image.fill(-1);
    auto copy=[&](lc::gpu::ResolveRegion r) {
        for(int y=r.top;y<r.bottom;++y) for(int x=r.left;x<r.right;++x)
            image[(r.destinationY+y-r.top)*8+r.destinationX+x-r.left]=y*8+x;
    };
    copy(placeResolveRegion(2,1,5,4,0,0,8,8));
    copy(placeResolveRegion(5,5,8,8,0,0,8,8));
    for(int y=0;y<8;++y) for(int x=0;x<8;++x) {
        bool written=(x>=2 && x<5 && y>=1 && y<4)||(x>=5 && y>=5);
        assert(image[y*8+x]==(written ? y*8+x : -1));
    }
    auto full=placeResolveRegion(0,0,8,8,0,0,8,8);
    assert(full.destinationX==0 && full.destinationY==0 && full.right==8 && full.bottom==8);
    auto atlas=placeResolveRegion(2,1,7,6,4,4,8,8);
    assert(atlas.destinationX==6 && atlas.destinationY==5 && atlas.right==4 && atlas.bottom==4);
    auto outside=placeResolveRegion(3,2,7,7,8,8,8,8);
    assert(outside.right==outside.left && outside.bottom==outside.top);
    // Existing volume assembly records each LUT slice in a compact 16x16 host
    // texture. Its source atlas X must not become the destination slice X.
    // The 16-wide logical slice has a 32-texel aligned destination pitch.
    auto volume=placeResolveRegion(480,0,496,16,0,0,32,16,true);
    assert(volume.destinationX==0 && volume.destinationY==0 && volume.right==496 && volume.bottom==16);
    puts("PASS: partial resolves retain raster coordinates, atlas offsets and untouched borders");
}
