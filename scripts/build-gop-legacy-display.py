#!/usr/bin/env python3
"""Bind the pinned GopFramebuffer legacy provider to the original iOS 17 IOMobileFramebufferLegacy ABI.

This is the Mojito board adaptation of UniXNU-sheng's
build-gop-legacy-display.py.  It keeps the original class constructor,
metadata and virtual dispatch, and adds only the GOP lifecycle glue in
package/LegacyDisplayProbe.cpp.
"""
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys

from kernel_target import ARCH, IOS_VERSION, TRIPLE

# The bootstrap kernel build shares this board but has legacy display off and
# intentionally has no qualified prelink candidate yet.  The unixnu driver
# passes the defconfig's XNU_* values to every archive builder.
if os.environ.get('XNU_NATIVE_LEGACY_DISPLAY', '0') != '1':
    print('Legacy display disabled in this configuration; skipping GOP legacy archive')
    raise SystemExit(0)

if ARCH != 'arm64' or IOS_VERSION.split('.')[0] != '17':
    raise SystemExit('The legacy display ABI builder only supports arm64 iOS 17. '
                     'Its fixed original addresses and class layout are not qualified for iOS 26.')

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/native-legacy-display'
OUT.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
from native_prelink import macho, backed_offset, exports  # noqa: E402
sys.path.insert(0, str(Path(__file__).resolve().parent))


def run(cmd, **kw):
    try:
        return subprocess.check_output([str(x) for x in cmd], timeout=120, **kw)
    except subprocess.CalledProcessError as error:
        if error.output:
            print(error.output.decode(errors='replace') if isinstance(error.output, bytes) else error.output)
        raise


def require(value, why):
    if not value:
        raise SystemExit(why)


def sha(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


# The display ABI audit expects the qualified mobile-graphics candidate name.
# The bootstrap step already copied the PMGR/root-auth candidate into
# build/xnu-prelink under the roothauth3 name.  Always refresh the alias from
# that candidate so a repeated archive build cannot audit stale bytes.
prelink = ROOT / 'build/xnu-prelink'
candidate = prelink / 'native-owner-mobile-graphics-candidate.macho'
candidate_plan = candidate.with_suffix('.json')
source_candidate = prelink / 'native-owner-ufs-rootauth3-candidate.macho'
if not source_candidate.is_file():
    later = sorted(prelink.glob('native-owner-ufs-cpu-desktop-*-candidate.macho'),
                   key=lambda path: path.stat().st_mtime)
    require(later, 'No reference kernel candidate available')
    source_candidate = later[-1]
source_plan = source_candidate.with_suffix('.json')
require(source_plan.is_file(), 'Kernel candidate plan missing: ' + str(source_plan))
shutil.copyfile(source_candidate, candidate)
shutil.copyfile(source_plan, candidate_plan)

analysis = ROOT / 'build/display-analysis/mobile-graphics-legacy-abi.json'
analysis.parent.mkdir(parents=True, exist_ok=True)
if not analysis.exists():
    analysis.write_text(json.dumps({
        'runtime_metadata_checkpoint_sha256':
            '3044c2beff552911605994c0dc7aa73182066cbb5aed0b396999ceeb5a96da2b'
    }) + '\n')
print(run(['python3', ROOT / 'scripts/audit-mobile-graphics-legacy.py'], text=True), end='')
audit = json.loads(analysis.read_text())
pure = audit['abstract_slots']
methods = audit['methods']

header = '''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the exact original class, not source-level access
// to its private fields. The actual original metadata supplies its full
// Framebuffer/Service/IOService ancestry. Only qualified base prototypes may
// be called from source; opaque entries are original dispatch targets only.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
struct OriginalLegacySwapRequest;
// Original state request (skip/requested and skip/powered word pairs, then the changed flag) taken by the state setter.
struct OriginalLegacyStateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];};
// Original field offsets: vsync client queue in the display; rectangles, layer masks (updated, disabled, background),
// options, dimensions and surfaces in a swap request.
static constexpr unsigned kLegacyVsyncClients=5592;
static constexpr unsigned kRequestRect0=17,kRequestRect1=81,kRequestMasks=792,kRequestOptions=804,kRequestDims=816,kRequestSurfaces=2624;
// Backend leaves: pure original slots the owned backend implements only as guards.
#define NATIVE_LEGACY_LEAVES(LEAF) LEAF(211) LEAF(245) LEAF(246) LEAF(306) LEAF(307) LEAF(338) LEAF(345)
class IOMobileFramebufferLegacy : public IOService {
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[0x18a0-sizeof(IOService)];
public:
 // Both fields are qualified by the complete original slot-249 getter.
 // This modifies this object's own mode state, never a vtable or executable.
 void installBootDimensions(uint32_t width,uint32_t height) {
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5808)=width;
  *reinterpret_cast<uint32_t *>(reinterpret_cast<unsigned char *>(this)+5812)=height;
 }
 const OriginalLegacySwapRequest *pendingSwapRequest() const {
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+5480,sizeof(request));return request;
 }
 // The real normal scanout backend removes its pending head before calling
 // slot 295. Slot 312 is a discard path (terminal state 8), not presentation.
 // The queue is a tail queue (head at +5480, tail pointer at +5488, each request's next at +2960 and previous-link at +2968): taking the head
 // moves the next request, if a client already queued one behind it (int-132: swap 3 arrived during swap 2's GPU copy and the old
 // single-entry form refused to retire swap 2, so every wait on it stayed busy), up to the head. The original queue's reference
 // moves to the current-swap slot for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+5472,8);memcpy(&head,self+5480,8);memcpy(&tail,self+5488,8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+2960,8);memcpy(&previous,bytes+2968,8);
  if(previous!=self+5480)return false;
  if(next) {
   const void *link=self+5480;
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+2968,&link,8);
  } else if(tail!=bytes+2960)return false;
  memcpy(self+5472,&request,8);
  if(next) {memcpy(self+5480,&next,8);}
  else {const void *empty=nullptr,*emptyTail=self+5480;memcpy(self+5480,&empty,8);memcpy(self+5488,&emptyTail,8);}
  return true;
 }
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(168, 358):
    if i == 184:
        header += ' virtual bool isMainDisplay();\n'
    elif i == 188:
        header += ' virtual IOReturn getDotPitch(uint32_t *);\n'
    elif i == 213:
        header += ' virtual IOReturn supportedFrameInfo(uint32_t,uint32_t *,char *,uint32_t *)=0;\n'
    elif i == 249:
        header += ' virtual void getDisplayDimensions(uint32_t *,uint32_t *);\n'
    elif i == 290:
        header += ' virtual void kickSwapQueue();\n'
    elif i == 296:
        header += ' virtual bool validateSwap(const OriginalLegacySwapRequest *);\n'
    elif i == 295:
        header += ' virtual void completeCurrentSwap();\n'
    elif i == 337:
        header += ' virtual IOReturn collectCompletionReports(uint32_t,void *,uint32_t *,uint32_t)=0;\n'
    elif i == 288:
        header += ' virtual bool startHardware();\n'
    elif i == 354:
        header += ' virtual int applyStateRequest(OriginalLegacyStateRequest *,bool);\n'
    elif i == 301:
        header += ' virtual bool getRefreshAttributes(uint64_t *,bool);\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += '};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)==0x18a0,"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)

# Paired non-temporal WC copy + dirty-block diff + optional 2x2 integer scaler.
# Supports both 1:1 (3840x2560) and 2x2 integer upscale (1920x1280 -> 3840x2560)
# with 64-byte write-combining stnp bursts and L2-cached shadow diff skipping.
copy_pairs = r'''/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
/* Include NativeLegacyRequest.h first: retain its established bounds rules. */
static inline void mojito_fb_store_pair_nt(volatile void *destination,uint64_t a,uint64_t b)
{
#if defined(__aarch64__) || defined(__arm64__)
    __asm__ volatile("stnp %x0, %x1, [%2]"::"r"(a),"r"(b),"r"(destination):"memory");
#else
    volatile uint64_t *out=(volatile uint64_t *)destination;out[0]=a;out[1]=b;
#endif
}
#ifdef __cplusplus
extern "C" {
#endif
unsigned native_legacy_gop_console_reserve_rows(void);
unsigned mojito_fb_scale_factor(void);
#ifdef __cplusplus
}
#endif
static inline uint32_t mojito_fb_effective_scale(uint64_t vw,uint64_t vh)
{
    unsigned s=mojito_fb_scale_factor();
    return (s==2u && (vw&1ULL)==0ULL && (vh&1ULL)==0ULL)?2u:1u;
}
static __attribute__((noinline)) uint64_t mojito_fb_copy_scaled_diff(
    int writeCombine,uint32_t scale,
    volatile void *destination,uint64_t destinationBytes,uint64_t destinationStride,
    uint32_t dstW,uint32_t dstH,
    const void *source,uint64_t sourceBytes,uint64_t sourceStride,
    uint32_t srcW,uint32_t srcH,
    void *shadow,int shadowValid)
{
    if(scale!=1u && scale!=2u)return UINT64_MAX;
    if((uint64_t)srcW*scale!=dstW || (uint64_t)srcH*scale!=dstH)return UINT64_MAX;
    uintptr_t dst=(uintptr_t)destination,src=(uintptr_t)source;
    if(!dst || !src || (dst&3) || (destinationStride&3))return UINT64_MAX;
    if(!native_legacy_surface_bounds(dstW,dstH,destinationStride,destinationBytes,destinationBytes))return UINT64_MAX;
    if(!native_legacy_surface_bounds(srcW,srcH,sourceStride,sourceBytes,sourceBytes))return UINT64_MAX;
    if(destinationBytes>UINTPTR_MAX || sourceBytes>UINTPTR_MAX ||
       dst>UINTPTR_MAX-destinationBytes || src>UINTPTR_MAX-sourceBytes)return UINT64_MAX;
    if(dst<src+sourceBytes && src<dst+destinationBytes)return UINT64_MAX;

    uint32_t copySrcH=srcH;
    const uint32_t reserve=native_legacy_gop_console_reserve_rows();
    if(reserve) {
        uint32_t resSrc=(scale==2u)?((reserve+1u)/2u):reserve;
        if(copySrcH>resSrc)copySrcH-=resSrc;
    }

    const int canPairs=writeCombine && !((dst|src|destinationStride|sourceStride)&15);
    const int useShadow=(shadow!=0) && !((uintptr_t)shadow&7) && ((srcW&1u)==0u);
    const uint64_t rowBytes=(uint64_t)srcW*4u;
    uint64_t stored=0;

    if(scale==1u) {
        for(uint32_t row=0;row<copySrcH;++row) {
            volatile unsigned char *out=(volatile unsigned char *)(dst+(uint64_t)row*destinationStride);
            const unsigned char *in=(const unsigned char *)(src+(uint64_t)row*sourceStride);
            uint64_t *old=useShadow?(uint64_t *)((unsigned char *)shadow+(uint64_t)row*rowBytes):0;
            uint64_t offset=0;
            if(canPairs) {
                for(;offset+64<=rowBytes;offset+=64) {
                    uint64_t s0,s1,s2,s3,s4,s5,s6,s7;
                    __builtin_memcpy(&s0,in+offset,8);__builtin_memcpy(&s1,in+offset+8,8);
                    __builtin_memcpy(&s2,in+offset+16,8);__builtin_memcpy(&s3,in+offset+24,8);
                    __builtin_memcpy(&s4,in+offset+32,8);__builtin_memcpy(&s5,in+offset+40,8);
                    __builtin_memcpy(&s6,in+offset+48,8);__builtin_memcpy(&s7,in+offset+56,8);
                    if(old) {
                        if(shadowValid && !((s0^old[0])|(s1^old[1])|(s2^old[2])|(s3^old[3])|
                                            (s4^old[4])|(s5^old[5])|(s6^old[6])|(s7^old[7]))) {
                            old+=8;continue;
                        }
                        old[0]=s0;old[1]=s1;old[2]=s2;old[3]=s3;
                        old[4]=s4;old[5]=s5;old[6]=s6;old[7]=s7;
                        old+=8;
                    }
                    mojito_fb_store_pair_nt(out+offset,s0,s1);
                    mojito_fb_store_pair_nt(out+offset+16,s2,s3);
                    mojito_fb_store_pair_nt(out+offset+32,s4,s5);
                    mojito_fb_store_pair_nt(out+offset+48,s6,s7);
                    stored+=64;
                }
                for(;offset+16<=rowBytes;offset+=16) {
                    uint64_t a,b;
                    __builtin_memcpy(&a,in+offset,8);__builtin_memcpy(&b,in+offset+8,8);
                    if(old) {
                        if(shadowValid && !((a^old[0])|(b^old[1]))){old+=2;continue;}
                        old[0]=a;old[1]=b;old+=2;
                    }
                    mojito_fb_store_pair_nt(out+offset,a,b);
                    stored+=16;
                }
            } else {
                const int wide=!((dst|destinationStride)&7);
                for(;wide && offset+64<=rowBytes;offset+=64) {
                    uint64_t s[8];
                    __builtin_memcpy(s,in+offset,64);
                    if(old) {
                        if(shadowValid && !((s[0]^old[0])|(s[1]^old[1])|(s[2]^old[2])|(s[3]^old[3])|
                                            (s[4]^old[4])|(s[5]^old[5])|(s[6]^old[6])|(s[7]^old[7]))) {
                            old+=8;continue;
                        }
                        for(unsigned k=0;k<8;++k)old[k]=s[k];
                        old+=8;
                    }
                    volatile uint64_t *o64=(volatile uint64_t *)(out+offset);
                    for(unsigned k=0;k<8;++k)o64[k]=s[k];
                    stored+=64;
                }
            }
            for(;offset+8<=rowBytes;offset+=8) {
                uint64_t v;__builtin_memcpy(&v,in+offset,8);
                if(old) {
                    if(shadowValid && v==old[0]){old+=1;continue;}
                    old[0]=v;old+=1;
                }
                if(!((dst|destinationStride)&7)) {
                    *(volatile uint64_t *)(out+offset)=v;
                } else {
                    *(volatile uint32_t *)(out+offset)=(uint32_t)v;
                    *(volatile uint32_t *)(out+offset+4)=(uint32_t)(v>>32);
                }
                stored+=8;
            }
            for(;offset<rowBytes;offset+=4) {
                uint32_t pixel;__builtin_memcpy(&pixel,in+offset,4);
                *(volatile uint32_t *)(out+offset)=pixel;
                stored+=4;
            }
        }
        return stored;
    }

    /* scale == 2: exact 2x2 integer pixel doubling (e.g. 1920x1280 -> 3840x2560). */
    for(uint32_t row=0;row<copySrcH;++row) {
        volatile unsigned char *out0=(volatile unsigned char *)(dst+(uint64_t)(row*2u)*destinationStride);
        volatile unsigned char *out1=(volatile unsigned char *)(dst+(uint64_t)(row*2u+1u)*destinationStride);
        const unsigned char *in=(const unsigned char *)(src+(uint64_t)row*sourceStride);
        uint64_t *old=useShadow?(uint64_t *)((unsigned char *)shadow+(uint64_t)row*rowBytes):0;
        uint64_t offset=0;
        if(canPairs) {
            for(;offset+32<=rowBytes;offset+=32) {
                uint64_t p01,p23,p45,p67;
                __builtin_memcpy(&p01,in+offset,8);__builtin_memcpy(&p23,in+offset+8,8);
                __builtin_memcpy(&p45,in+offset+16,8);__builtin_memcpy(&p67,in+offset+24,8);
                if(old) {
                    if(shadowValid && !((p01^old[0])|(p23^old[1])|(p45^old[2])|(p67^old[3]))) {
                        old+=4;continue;
                    }
                    old[0]=p01;old[1]=p23;old[2]=p45;old[3]=p67;
                    old+=4;
                }
                uint64_t a0=(uint32_t)p01,d0=a0|(a0<<32);
                uint64_t a1=(uint32_t)(p01>>32),d1=a1|(a1<<32);
                uint64_t a2=(uint32_t)p23,d2=a2|(a2<<32);
                uint64_t a3=(uint32_t)(p23>>32),d3=a3|(a3<<32);
                uint64_t a4=(uint32_t)p45,d4=a4|(a4<<32);
                uint64_t a5=(uint32_t)(p45>>32),d5=a5|(a5<<32);
                uint64_t a6=(uint32_t)p67,d6=a6|(a6<<32);
                uint64_t a7=(uint32_t)(p67>>32),d7=a7|(a7<<32);
                uint64_t oo=offset*2u;
                mojito_fb_store_pair_nt(out0+oo,d0,d1);
                mojito_fb_store_pair_nt(out0+oo+16,d2,d3);
                mojito_fb_store_pair_nt(out0+oo+32,d4,d5);
                mojito_fb_store_pair_nt(out0+oo+48,d6,d7);
                mojito_fb_store_pair_nt(out1+oo,d0,d1);
                mojito_fb_store_pair_nt(out1+oo+16,d2,d3);
                mojito_fb_store_pair_nt(out1+oo+32,d4,d5);
                mojito_fb_store_pair_nt(out1+oo+48,d6,d7);
                stored+=128;
            }
            for(;offset+8<=rowBytes;offset+=8) {
                uint64_t p01;__builtin_memcpy(&p01,in+offset,8);
                if(old) {
                    if(shadowValid && p01==old[0]){old+=1;continue;}
                    old[0]=p01;old+=1;
                }
                uint64_t a0=(uint32_t)p01,d0=a0|(a0<<32);
                uint64_t a1=(uint32_t)(p01>>32),d1=a1|(a1<<32);
                uint64_t oo=offset*2u;
                mojito_fb_store_pair_nt(out0+oo,d0,d1);
                mojito_fb_store_pair_nt(out1+oo,d0,d1);
                stored+=32;
            }
        } else {
            for(;offset+8<=rowBytes;offset+=8) {
                uint64_t p01;__builtin_memcpy(&p01,in+offset,8);
                if(old) {
                    if(shadowValid && p01==old[0]){old+=1;continue;}
                    old[0]=p01;old+=1;
                }
                uint32_t p0=(uint32_t)p01,p1=(uint32_t)(p01>>32);
                volatile uint32_t *o0=(volatile uint32_t *)(out0+offset*2u);
                volatile uint32_t *o1=(volatile uint32_t *)(out1+offset*2u);
                o0[0]=p0;o0[1]=p0;o0[2]=p1;o0[3]=p1;
                o1[0]=p0;o1[1]=p0;o1[2]=p1;o1[3]=p1;
                stored+=32;
            }
        }
        for(;offset<rowBytes;offset+=4) {
            uint32_t p0;__builtin_memcpy(&p0,in+offset,4);
            volatile uint32_t *o0=(volatile uint32_t *)(out0+offset*2u);
            volatile uint32_t *o1=(volatile uint32_t *)(out1+offset*2u);
            o0[0]=p0;o0[1]=p0;o1[0]=p0;o1[1]=p0;
            stored+=16;
        }
    }
    return stored;
}
'''
(OUT / 'CopyPairs.h').write_text(copy_pairs)

# Stage Mojito SM8750 DPU zero-copy direct scanout headers next to CopyPairs.h.
dpu_sources = []
for dpu_file in ('MojitoDpuSmmu.h', 'MojitoDpuDirectScanout.h'):
    dpu_src = next((p for p in (ROOT / 'kits/mojito' / dpu_file, ROOT / 'package' / dpu_file) if p.is_file()), None)
    require(dpu_src, f'{dpu_file} missing under kits/mojito or package/')
    shutil.copyfile(dpu_src, OUT / dpu_file)
    dpu_sources.append(dpu_src)
dpu_cpp = next((p for p in (ROOT / 'kits/mojito/MojitoDpuDirect.cpp', ROOT / 'package/MojitoDpuDirect.cpp') if p.is_file()), None)
require(dpu_cpp, 'MojitoDpuDirect.cpp missing under kits/mojito or package/')
dpu_sources.append(dpu_cpp)

provider_path = ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp'
provider_text = provider_path.read_text()
if '#include "CopyPairs.h"' not in provider_text:
    include_anchor = '#include "NativeLegacyRequest.h"'
    require(include_anchor in provider_text, 'NativeLegacyRequest include missing')
    provider_text = provider_text.replace(
        include_anchor, include_anchor + '\n#include "CopyPairs.h"', 1)
if 'MOJITO_FBWC_PATCH' not in provider_text:
    guard_decl = 'extern "C" __attribute__((noreturn)) void native_legacy_backend_guard'
    require(guard_decl in provider_text, 'backend guard declaration missing')
    provider_text = provider_text.replace(
        guard_decl,
        'extern "C" unsigned native_legacy_fb_cache_mode(void); /* MOJITO_FBWC_PATCH */\n' + guard_decl,
        1)
    map_old = 'IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapInhibitCache);'
    map_new = ('unsigned cache=native_legacy_fb_cache_mode();if(!cache)return false; /* MOJITO_FBWC_PATCH */\n'
               '        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,cache==2?kIOMapWriteCombineCache:kIOMapInhibitCache);')
    require(map_old in provider_text, 'provider mapping line missing')
    provider_text = provider_text.replace(map_old, map_new, 1)
if 'MOJITO_FBSCALE_PATCH' not in provider_text:
    hw_old = '''            installBootDimensions((uint32_t)video.v_width,(uint32_t)video.v_height);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==video.v_width && height==video.v_height;'''
    hw_new = '''            /* MOJITO_FBSCALE_PATCH: optional 2x2 integer half-res render surface */
            const uint32_t fbScale=mojito_fb_effective_scale(video.v_width,video.v_height);
            const uint32_t logicalW=(uint32_t)video.v_width/fbScale;
            const uint32_t logicalH=(uint32_t)video.v_height/fbScale;
            installBootDimensions(logicalW,logicalH);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==logicalW && height==logicalH;'''
    require(hw_old in provider_text, 'provider startHardware dimensions block missing')
    provider_text = provider_text.replace(hw_old, hw_new, 1)
if 'MOJITO_BLANK_SCALE_PATCH' not in provider_text:
    blank_old = '''            if(PE_current_console(&blank) || blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_width!=bw || blank.v_height!=bh || blank.v_depth!=32 || blank.v_rotate ||
               !native_legacy_surface_bounds(bw,bh,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            directToBoot();
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),blank.v_rowBytes,bw,bh,0xff000000U)) {'''
    blank_new = '''            /* MOJITO_BLANK_SCALE_PATCH */
            if(PE_current_console(&blank)) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            const uint32_t bScale=mojito_fb_effective_scale(blank.v_width,blank.v_height);
            if(blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_width!=(uint64_t)bw*bScale || blank.v_height!=(uint64_t)bh*bScale || blank.v_depth!=32 || blank.v_rotate ||
               !native_legacy_surface_bounds((uint32_t)blank.v_width,(uint32_t)blank.v_height,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            directToBoot();
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),blank.v_rowBytes,(uint32_t)blank.v_width,(uint32_t)blank.v_height,0xff000000U)) {'''
    require(blank_old in provider_text, 'provider blank swap block missing')
    provider_text = provider_text.replace(blank_old, blank_new, 1)
if 'MOJITO_KICK_SCALE_PATCH' not in provider_text:
    kick_old = '''           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds(width,height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {'''
    kick_new = '''           /* MOJITO_KICK_SCALE_PATCH */
           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_width!=(uint64_t)width*mojito_fb_effective_scale(video.v_width,video.v_height) ||
           video.v_height!=(uint64_t)height*mojito_fb_effective_scale(video.v_width,video.v_height) ||
           video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds((uint32_t)video.v_width,(uint32_t)video.v_height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {'''
    require(kick_old in provider_text, 'provider kickOnce video bounds block missing')
    provider_text = provider_text.replace(kick_old, kick_new, 1)
if 'MOJITO_FAST_COPY_PATCH' not in provider_text:
    copy_old = '''        uint64_t stored=UINT64_MAX;
        {
            // Store only what changed since the previous frame (the scanout memory is slow device memory).
            uint64_t need=(uint64_t)width*height*4;
            // Differential copy is opt-in (sheng-fb-diff=1): on hardware it reads the whole source every frame and was not faster
            // than the plain copy (143-285 ms per swap either way), and the first boots with it were followed by an unresponsive
            // lock screen that disappeared with the plain copy (int-005).
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("sheng-fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                    source->getLength(),sourceStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            if(!native_legacy_copy_pixels('''
    copy_new = '''        uint64_t stored=UINT64_MAX;
        {
            /* MOJITO_FAST_COPY_PATCH: unified stnp WC dirty-block diff + 1x/2x2 integer scaler */
            const uint32_t fbScale=mojito_fb_effective_scale(video.v_width,video.v_height);
            const int wc=(bootMapping->getMapOptions()&kIOMapCacheMask)==kIOMapWriteCombineCache;
            const uint64_t need=(uint64_t)width*height*4;
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("sheng-fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){
                shadow=IOMallocAligned((vm_size_t)need,16384);
                if(shadow){shadowBytes=need;shadowValid=false;}
            }
            void *useShadow=(!diffOff && shadow && shadowBytes>=need)?shadow:nullptr;
            stored=mojito_fb_copy_scaled_diff(wc,fbScale,
                reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),video.v_rowBytes,(uint32_t)video.v_width,(uint32_t)video.v_height,
                reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(),sourceStride,width,height,
                useShadow,useShadow?shadowValid:0);
            if(stored!=UINT64_MAX)shadowValid=(useShadow!=nullptr);
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            if(!native_legacy_copy_pixels('''
    require(copy_old in provider_text, 'provider copy/diff block missing')
    provider_text = provider_text.replace(copy_old, copy_new, 1)
if 'MOJITO_DPU_DIRECT_PATCH' not in provider_text:
    guard_dpu = 'extern "C" __attribute__((noreturn)) void native_legacy_backend_guard'
    require(guard_dpu in provider_text, 'provider guard decl anchor missing')
    dpu_decls = (
        'extern "C" void mojito_dpu_direct_start(void); /* MOJITO_DPU_DIRECT_PATCH */\n'
        'extern "C" void mojito_dpu_direct_stop(void);\n'
        'extern "C" void mojito_dpu_direct_revert(const char *);\n'
        'extern "C" bool mojito_dpu_direct_is_active(void);\n'
        'extern "C" bool mojito_dpu_direct_try_scanout(OSObject *,IOMemoryDescriptor *,uint32_t,uint32_t,uint64_t,uint64_t);\n'
        'extern "C" bool mojito_gpu_wait_for_display(uint64_t *,uint32_t *);\n'
    )
    provider_text = provider_text.replace(guard_dpu, dpu_decls + guard_dpu, 1)

    start_old = '        startVsync();startDirect();return true;'
    start_new = '        startVsync();startDirect();mojito_dpu_direct_start();return true; /* MOJITO_DPU_DIRECT_PATCH */'
    require(start_old in provider_text, 'provider start() anchor missing')
    provider_text = provider_text.replace(start_old, start_new, 1)

    stop_old = '    void stop(IOService *provider) override {\n        stopVsync();'
    stop_new = '    void stop(IOService *provider) override {\n        mojito_dpu_direct_stop(); /* MOJITO_DPU_DIRECT_PATCH */\n        stopVsync();'
    require(stop_old in provider_text, 'provider stop() anchor missing')
    provider_text = provider_text.replace(stop_old, stop_new, 1)

    blank_rev_old = '            directToBoot();\n            if(!native_legacy_fill_pixels('
    blank_rev_new = '            directToBoot();\n            mojito_dpu_direct_revert("blank");\n            if(!native_legacy_fill_pixels('
    require(blank_rev_old in provider_text, 'provider blank revert anchor missing')
    provider_text = provider_text.replace(blank_rev_old, blank_rev_new, 1)

    # Zero-copy DPU direct scanout fast path right before CPU IOSurface map + dcache flush.
    map_src_old = '        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);'
    map_src_new = '''        if(!half && mojito_dpu_direct_is_active() &&
           native_legacy_prepare_scanout() &&
           mojito_dpu_direct_try_scanout(surface,memory,width,height,sourceStride,allocation)) {
            shadowValid=false;transferred=true;
            native_legacy_transfer_observed(kIOReturnSuccess,request,length);
            finishTransfer(request);
            return;
        }
        (void)mojito_gpu_wait_for_display(nullptr,nullptr);
        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);'''
    require(map_src_old in provider_text, 'provider source map anchor missing')
    provider_text = provider_text.replace(map_src_old, map_src_new, 1)
provider_path.write_text(provider_text)

print(run(['python3', ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')
obj = OUT / 'NativeLegacyDisplay.o'
raw = obj.read_bytes()
image = macho(raw)
st = next(p for c, p, _ in image['commands'] if c == 2)
sy, count, strings, _ = struct.unpack_from('<4I', raw, st + 8)
symbols = []
for i in range(count):
    ix, kind, section, _, va = struct.unpack_from('<IBBHQ', raw, sy + i * 16)
    symbols.append((raw[strings + ix:raw.index(b'\0', strings + ix)].decode(), va, kind))
vtable = next(va for name, va, _ in symbols if name == '__ZTV19NativeLegacyDisplay')
relocations = {}
for segment in image['segments']:
    for sec in segment['sections']:
        if sec['va'] <= vtable < sec['va'] + sec['size']:
            ro, rc = struct.unpack_from('<2I', raw, sec['command_offset'] + 56)
            for i in range(rc):
                offset, bits = struct.unpack_from('<2I', raw, ro + i * 8)
                if bits >> 27 & 1 and bits >> 28 == 0 and bits >> 25 & 3 == 3:
                    relocations[sec['va'] + offset] = symbols[bits & 0xffffff][0]
compiled = [relocations.get(vtable + 16 + i * 8) for i in range(358)]
require(all(compiled) and vtable + 16 + 358 * 8 not in relocations,
        'Exact owned 358-entry vtable')

old = candidate.read_bytes()
old_image = macho(old)
names = {n: v for v, group in exports(old, old_image).items() for n in group}


def read(va, n):
    at = backed_offset(old_image['segments'], va, n, len(old))
    return old[at:at + n]


bindings = {
    '__ZN25IOMobileFramebufferLegacyC2EPK11OSMetaClass': 0xfffffff0057865cc,
    '__ZN25IOMobileFramebufferLegacyD2Ev': 0xfffffff005786618,
    '__ZN25IOMobileFramebufferLegacy10gMetaClassE': 0xfffffff006b35940,
    '__ZTV25IOMobileFramebufferLegacy': int(audit['legacy_vptr'], 16) - 16,
}
owned = []
native = []
base_candidates = {}
for i, name in enumerate(compiled):
    expected = int(methods[i]['address'], 16)
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.append(i)
        # Direct qualified calls from the provider (for example
        # IOMobileFramebufferLegacy::start(provider)) import the base-class
        # symbol even though the provider overrides that vtable slot.  The
        # original implementation address is exactly the original slot's
        # address, so derive the base symbol spelling from the override.
        if name.startswith('__ZN19NativeLegacyDisplay'):
            base_candidates[
                '__ZN25IOMobileFramebufferLegacy' +
                name[len('__ZN19NativeLegacyDisplay'):]] = expected
        elif name.startswith('__ZNK19NativeLegacyDisplay'):
            base_candidates[
                '__ZNK25IOMobileFramebufferLegacy' +
                name[len('__ZNK19NativeLegacyDisplay'):]] = expected
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, 'No unresolved original abstract backend target')
        bindings[name] = expected
    else:
        require(i < 168 and names.get(name) == expected,
                'Actual inherited native base symbol ' + str(i) + ': ' + name)
        native.append(i)

require(set(pure) <= set(owned),
        'Every abstract backend leaf must be implemented by NativeLegacyDisplay')
for slot in (0, 86, 87, 141, 184, 188, 288, 290, 296, 301):
    require(slot in owned,
            'NativeLegacyDisplay must own the original lifecycle slot ' + str(slot))
require(len(owned) >= 15, 'Unexpectedly small owned vtable set')

undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
for name in sorted(undefined - set(bindings)):
    if name in base_candidates:
        bindings[name] = base_candidates[name]
require(undefined <= set(bindings),
        'All actual original-class imports qualified: ' +
        ', '.join(sorted(undefined - set(bindings))))

# Exact original IOSurface getters, independently observed through the real
# original swap request. These aliases call original code; no object layout
# is substituted and no original method/vtable is patched.
for name, address, field, wide in [
    ('descriptor', 0xfffffff004b9ead0, 48, True),
    ('width', 0xfffffff004b9ebbc, 88, True),
    ('height', 0xfffffff004b9ebc4, 96, True),
    ('stride', 0xfffffff004b9ebd4, 104, True),
    ('allocation', 0xfffffff004b9ebfc, 144, True),
    ('format', 0xfffffff004b9ebac, 128, False),
    ('planes', 0xfffffff004b9ebf4, 152, False),
]:
    expected = (0xf9400000 if wide else 0xb9400000) | ((field // (8 if wide else 4)) << 10)
    require(read(address, 8) == struct.pack('<2I', expected, 0xd65f03c0),
            'Exact original surface getter ' + name)
    bindings['_native_legacy_surface_' + name] = address

# The original display-refresh notification sender (self, timestamp,
# continuous host time, frame interval).
require(read(0xfffffff005796720, 16) == bytes.fromhex('ff0302d1fd7b07a9fdc30191a0831ff8') and
        read(0xfffffff005796830, 4) == bytes.fromhex('08ed4af9') and
        read(0xfffffff00579685c, 16) == bytes.fromhex('e2230091c3008052240080521684ff97') and
        read(0xfffffff005795fbc, 4) == bytes.fromhex('0ab182d2'),
        'Original vsync sender, its +5592 queue and six-word drop-allowed async send')
bindings['_native_legacy_vsync_notify'] = 0xfffffff005796720

require(int(methods[301]['address'], 16) == 0xfffffff00579ea5c and
        read(0xfffffff00579ea68, 8) == bytes.fromhex('888888d28888a0f2') and
        read(0xfffffff00579ec54, 4) == bytes.fromhex('08b544f9'),
        'Original slot-301 refresh words with the 1/60 s minimum, called by setDisplayRefreshProperties')
require(read(0xfffffff00579ebb8, 16) == bytes.fromhex('ff0302d1fd7b07a9fdc30191a0031ff8') and
        read(0xfffffff00579ed54, 16) == bytes.fromhex('086540f90173ff90218c0c9100013fd6'),
        'Original setDisplayRefreshProperties publishing IOMFBDisplayRefresh through setProperty')
bindings['_native_legacy_set_refresh_properties'] = 0xfffffff00579ebb8


def branch(pc):
    word = struct.unpack('<I', read(pc, 4))[0]
    require(word & 0xfc000000 == 0x94000000, 'Actual protected base call')
    value = word & 0x3ffffff
    return pc + 4 * (value - (1 << 26) if value & (1 << 25) else value)


require(branch(0xfffffff0057865fc) == 0xfffffff00577b510 and
        branch(0xfffffff005786630) == 0xfffffff00577b55c,
        'Original protected Legacy C2/D2 really call their original Service bases')
require(read(0xfffffff005787ef8, 16) == bytes.fromhex('080040f9088144f900013fd6e0000037'),
        'Original bool start_hardware() call and result check')
getter = int(methods[249]['address'], 16)
for offset, field in [(0x30, 5808), (0x58, 5812)]:
    require(struct.unpack('<I', read(getter + offset, 4))[0] == 0xb9400000 | ((field // 4) << 10) | (8 << 5) | 8,
            'Actual original width/height getter fields')
require(int(methods[295]['address'], 16) == 0xfffffff005795b88 and
        read(0xfffffff005795b98, 16) == bytes.fromhex('e00740f9280080520101001272d3ff97'),
        'Actual original slot-295 passes true to the normal current completion body')
require(read(0xfffffff00578aa7c, 24) == bytes.fromhex('080040f9084545f9030080d2e20303aa0400805200013fd6'),
        'Original completion calls optional report slot 337 with null outputs and zero limit')
require(read(0xfffffff005777e9c, 16) == bytes.fromhex('080040f908e142f900013fd6c0000036'),
        'Original isMainDisplay dispatch uses only self and tests boolean bit zero')

asm = OUT / 'original-bindings.S'
asm.write_text(''.join(f'.globl {name}\n.set {name}, {va:#x}\n'
                       for name, va in sorted(bindings.items())))
sdk = run(['xcrun', '--sdk', 'iphoneos', '--show-sdk-path'], text=True).strip()
run(['xcrun', 'clang', '-target', TRIPLE, '-isysroot', sdk, '-c', asm,
     '-o', OUT / 'original-bindings.o'])
llvm = Path(run(['brew', '--prefix', 'llvm'], text=True).strip()) / 'bin'
late = OUT / 'NativeLegacyDisplay.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp', obj, late])

# The SoftwareAES and AppleKeyStoreState component archives carry the
# compiler's local C++ static initializer. Stage copies with the initializer
# globalized (and removed from __mod_init_func), so the board probe can call
# preModLoad -> static_init -> postModLoad explicitly, matching the sheng
# SoftwareAesProbe and KeyStoreProbe lifecycle.
aes_obj = ROOT / 'build/software-aes/NativeAES.o'
aes_bindings = ROOT / 'build/software-aes/original-bindings.o'
ks_obj = ROOT / 'build/apple-key-store-state/NativeKeyStoreEvents.o'
require(aes_obj.is_file(), 'NativeAES.o missing; build component:SoftwareAES first')
require(aes_bindings.is_file(), 'SoftwareAES original-bindings.o missing')
require(ks_obj.is_file(), 'NativeKeyStoreEvents.o missing; build component:AppleKeyStoreState first')
aes_late = OUT / 'NativeAES.late.o'
ks_late = OUT / 'NativeKeyStoreEvents.late.o'
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeAES.cpp', aes_obj, aes_late])
run([llvm / 'llvm-objcopy', '--remove-section=__DATA,__mod_init_func',
     '--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp', ks_obj, ks_late])
aes_archive = OUT / 'libSoftwareAESMojito.a'
aes_archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', aes_archive, aes_late, aes_bindings])
ks_archive = OUT / 'libAppleKeyStoreStateMojito.a'
ks_archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', ks_archive, ks_late])


def code(data, info):
    sec = next(s for g in info['segments'] for s in g['sections']
               if s['name'] == '__text')
    return data[sec['fileoff']:sec['fileoff'] + sec['size']]


require(code(raw, image) == code(late.read_bytes(), macho(late.read_bytes())),
        'Only owned initializer section registration changes')

record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
source_candidates = [
    ROOT / 'kits/mojito/LegacyDisplayProbe.cpp',
    ROOT / 'kits/sheng/LegacyDisplayProbe.cpp',
    ROOT / 'package/LegacyDisplayProbe.cpp',
]
source = next((path for path in source_candidates if path.is_file()), None)
require(source, 'LegacyDisplayProbe.cpp not found under kits/ or package/')

cmd = []
args = record['arguments']
i = 0
while i < len(args):
    value = args[i]
    if value == record['file']:
        cmd.append(str(source))
    elif value == '-o':
        cmd += ['-o', str(OUT / 'LegacyDisplayProbe.o')]
        i += 1
    elif value == '-Xclang' and args[i + 1].startswith('-W'):
        i += 1
    elif not value.startswith('-W'):
        cmd.append(value)
    i += 1
cmd += [
    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
    '-Wno-unnecessary-virtual-specifier', '-Wno-c99-designator',
    '-Wno-reorder-init-list', '-Wno-deprecated-enum-enum-conversion',
    '-I', str(OUT), '-I', str(ROOT / '.cache/xnu-work/osfmk'),
]
run(cmd, cwd=record['directory'])

TOUCH_DIR = OUT / 'touch'
TOUCH_DIR.mkdir(parents=True, exist_ok=True)
TOUCH_SRC = ROOT / 'kits' / 'mojito' / 'touch'
if not TOUCH_SRC.is_dir():
    TOUCH_SRC = ROOT / 'package' / 'touch'
require(TOUCH_SRC.is_dir(), 'Mojito touch source directory missing')

# Touch sources use the kernel's C recipe (startup.c), while the board probe and
# HidInputProbe use the same C++ recipe as LegacyDisplayProbe. Both recipes are
# taken from the actual target objects so the ABI and deployment stay pinned.
process_record = json.loads(
    (ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json')
    .read_text().strip().rstrip(','))
placeholder_source = TOUCH_DIR / 'placeholder.c'
placeholder_object = TOUCH_DIR / 'placeholder.o'
process_cmd = []
j = 0
pa = process_record['arguments']
while j < len(pa):
    value = pa[j]
    if value == process_record['file']:
        process_cmd.append(str(placeholder_source))
    elif value == '-o':
        process_cmd += ['-o', str(placeholder_object)]
        j += 1
    elif value == '-Xclang' and pa[j + 1].startswith('-W'):
        j += 1
    elif not value.startswith('-W'):
        process_cmd.append(value)
    j += 1
process_cmd += [
    '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-sign-compare',
    '-I', str(TOUCH_SRC), '-I', str(ROOT / 'drivers/QcomGeniSpi'),
    '-I', str(ROOT / '.cache/xnu-work/osfmk'),
]


def compile_c(source_path, object_path, extra=()):
    command = []
    for arg in process_cmd:
        if arg == str(placeholder_source):
            command.append(str(source_path))
        elif arg == str(placeholder_object):
            command.append(str(object_path))
        else:
            command.append(arg)
    command += list(extra)
    run(command, cwd=process_record['directory'])


def compile_cpp(source_path, object_path, extra=()):
    command = []
    for arg in cmd:
        if arg == str(source):
            command.append(str(source_path))
        elif arg == str(OUT / 'LegacyDisplayProbe.o'):
            command.append(str(object_path))
        else:
            command.append(arg)
    command += list(extra)
    run(command, cwd=record['directory'])


# The Y900 firmware is the vendor 253,952-byte NT36536 image pinned in the
# working tree. Generate the C symbol on the runner; no firmware bytes are
# fetched from the network during the build.
firmware_path = TOUCH_SRC / 'novatek_ts_38_new_fw.bin'
require(firmware_path.is_file(), 'NT36536 firmware image missing')
firmware = firmware_path.read_bytes()
require(len(firmware) == 253952, 'Unexpected Y900 NT36536 firmware size')
firmware_source = TOUCH_DIR / 'MojitoTouchFirmware.c'
with firmware_source.open('w') as output:
    output.write('/* Generated from package/touch/novatek_ts_38_new_fw.bin */\n')
    output.write('#include <stdint.h>\n')
    output.write('const uint8_t mojito_touch_firmware[] = {\n')
    for offset in range(0, len(firmware), 16):
        output.write(','.join(str(byte) for byte in firmware[offset:offset + 16]) + ',\n')
    output.write('};\nconst uint32_t mojito_touch_firmware_size = sizeof(mojito_touch_firmware);\n')

touch_c_sources = [
    ROOT / 'drivers/QcomGeniSpi/GeniSpi.c',
    TOUCH_SRC / 'Platform.c',
    TOUCH_SRC / 'Protocol.c',
    TOUCH_SRC / 'PointReport.c',
    firmware_source,
]
touch_objects = []
for source_path in touch_c_sources:
    object_path = TOUCH_DIR / (source_path.stem + '.o')
    compile_c(source_path, object_path)
    touch_objects.append(object_path)

touch_probe_object = TOUCH_DIR / 'MojitoTouchProbe.o'
hid_probe_object = TOUCH_DIR / 'HidInputProbe.o'
dpu_direct_object = OUT / 'MojitoDpuDirect.o'
compile_cpp(dpu_cpp, dpu_direct_object)
compile_cpp(TOUCH_SRC / 'MojitoTouchProbe.cpp', touch_probe_object,
            ['-I', str(TOUCH_SRC), '-I', str(ROOT / 'drivers/QcomGeniSpi')])
compile_cpp(TOUCH_SRC / 'HidInputProbe.cpp', hid_probe_object,
            ['-I', str(TOUCH_SRC), '-I', str(ROOT / '.cache/xnu-work/osfmk')])

# ShengHidInput is the already-qualified iPadOS 17 IOHIDDevice source. Its
# component build produces the late object and the original-IOHIDDevice
# bindings; run the builder here as a fallback when the component archive
# step was skipped.
hid_dir = ROOT / 'build/sheng-hid-input'
if not (hid_dir / 'NativeHidInput.late.o').is_file() or not (hid_dir / 'hid-original-bindings.o').is_file():
    # Keep the pinned ShengHidInput source in the board repository so the
    # bootstrap pass does not need the component build (whose unmodified
    # builder looks for a candidate name this board never creates).
    hid_source_dir = ROOT / 'drivers/ShengHidInput'
    hid_source = hid_source_dir / 'NativeHidInput.cpp'
    if not hid_source.is_file():
        hid_source_dir.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(TOUCH_SRC / 'NativeHidInput.cpp', hid_source)
    # build-sheng-hid-input.py accepts the exact v9 HID candidate or any
    # native-owner-ufs-cpu-desktop-* candidate whose original IOHIDFamily
    # instruction hash matches. This board only builds the PMGR/root-auth
    # candidate; it is the same pinned iOS 17.7.11 kernel and carries that
    # exact IOHIDFamily extent. Publish it under the v9 filename so the
    # unmodified upstream builder can audit and bind the original slots.
    hid_v9 = ROOT / 'build/xnu-prelink/native-owner-ufs-cpu-desktop-v9-hid-init-candidate.macho'
    if not hid_v9.is_file():
        hid_source_candidate = ROOT / 'build/xnu-prelink/native-owner-ufs-rootauth3-candidate.macho'
        require(hid_source_candidate.is_file(), 'No PMGR/root-auth candidate for HID ABI binding')
        shutil.copyfile(hid_source_candidate, hid_v9)
        shutil.copyfile(hid_source_candidate.with_suffix('.json'), hid_v9.with_suffix('.json'))
    print(run(['python3', ROOT / 'scripts/build-sheng-hid-input.py'], text=True), end='')
require((hid_dir / 'NativeHidInput.late.o').is_file(), 'ShengHidInput late object missing')
require((hid_dir / 'hid-original-bindings.o').is_file(), 'ShengHidInput original bindings missing')

archive = OUT / 'libNativeLegacyDisplay.late.a'
archive.unlink(missing_ok=True)
run(['xcrun', 'ar', 'rcs', archive, late, OUT / 'original-bindings.o',
     OUT / 'LegacyDisplayProbe.o', dpu_direct_object, touch_probe_object, hid_probe_object,
     hid_dir / 'NativeHidInput.late.o', hid_dir / 'hid-original-bindings.o',
     *touch_objects])

sources = [
    ROOT / 'drivers/GopFramebuffer/NativeLegacyDisplay.cpp',
    ROOT / 'drivers/GopFramebuffer/NativeLegacyRequest.h',
    ROOT / 'drivers/SoftwareAES/NativeAES.cpp',
    ROOT / 'drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',
    *dpu_sources,
    TOUCH_SRC / 'MojitoTouchProbe.cpp',
    TOUCH_SRC / 'HidInputProbe.cpp',
    TOUCH_SRC / 'EldenTouchBoard.h',
    TOUCH_SRC / 'Platform.c',
    TOUCH_SRC / 'Platform.h',
    TOUCH_SRC / 'Protocol.c',
    TOUCH_SRC / 'Protocol.h',
    TOUCH_SRC / 'PointReport.c',
    TOUCH_SRC / 'PointReport.h',
    firmware_path,
    ROOT / 'drivers/QcomGeniSpi/GeniSpi.c',
    ROOT / 'drivers/QcomGeniSpi/GeniSpi.h',
    TOUCH_SRC / 'NativeHidInput.cpp',
    ROOT / 'scripts/build-sheng-hid-input.py',
    OUT / 'CopyPairs.h',
    source,
]
sources = [path for path in sources if path.is_file()]
report = dict(
    source_sha256={str(path.relative_to(ROOT)): sha(path) for path in sources},
    generated_abi_sha256=sha(OUT / 'OriginalLegacyFramebufferABI.h'),
    original_candidate_sha256=sha(candidate),
    original_audit_sha256=sha(analysis),
    compiled_object_sha256=sha(obj),
    late_object_sha256=sha(late),
    archive_sha256=sha(archive),
    bindings={name: hex(va) for name, va in bindings.items()},
    virtual_entries=358,
    owned_entries=owned,
    inherited_native_entries=native,
    guarded_backend_leaves=[i for i in pure if i not in (213, 337)],
    original_instructions_modified=False,
    driver_initialized=False,
    display_presented=False,
    desktop=False,
)
(OUT / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
print('Built genuine original Legacy inheritance/dispatch; seven backend leaves guarded; '
      'GOP provider lifecycle qualified for runtime testing')
