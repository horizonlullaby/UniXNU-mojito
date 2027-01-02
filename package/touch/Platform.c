/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Mojito / Lenovo Legion Y900 13 TLMM GPIO48..51 bit-bang SPI transport.
 *
 * Y900's GENI SE4 (spi@a90000) is handed off in GPI/GSI DMA mode with
 * GENI_IF_DISABLE_RO=1, and SE_FIFO_IF_DISABLE (+0x2008) is TrustZone/XPU
 * protected (EL1 read = Synchronous External Abort). Following Y900's own
 * working macOS ErhaiTouch driver, bypass GENI SE4/QUP/GCC completely and
 * drive GPIO48 (MISO), GPIO49 (MOSI), GPIO50 (CLK), GPIO51 (CS) directly as
 * plain TLMM GPIOs (mux=0, SPI Mode 0, MSB-first, active-low CS).
 *
 * Critical SM8750 TLMM detail: GPIO_CFG bit 11 is EGPIO_PRESENT and bit 12
 * is EGPIO_ENABLE. When EGPIO_PRESENT=1, EGPIO_ENABLE must be set to 1 so
 * APPS/TLMM owns the pad rather than QUP/EGPIO.
 */
#include "Platform.h"
#include "EldenTouchBoard.h"

#define TLMM_CFG_OFFSET      0x00u
#define TLMM_IN_OUT_OFFSET   0x04u
#define TLMM_INTR_CFG_OFFSET 0x08u

#define TLMM_IO_IN_BIT       1u
#define TLMM_IO_OUT_BIT      2u

#define TLMM_DRV_4MA         0x40u
#define TLMM_DRV_6MA         0x80u
#define TLMM_DRV_8MA         0xc0u
#define TLMM_OE_BIT          0x200u
#define TLMM_VERIFY_MASK     0x23cu /* OE (bit 9) + FUNC_SEL (bits 5:2) */
#define TLMM_EGPIO_MASK      0x1800u
#define TLMM_EGPIO_BLOCKED   0x0800u /* EGPIO_PRESENT=1, EGPIO_ENABLE=0 */
#define TLMM_INTR_CLEAR_MASK (~0x81u) /* clear INTR_ENABLE (0) and DIR_CONN_EN (7) */

#define PIN_MISO 0u /* GPIO48 */
#define PIN_MOSI 1u /* GPIO49 */
#define PIN_CLK  2u /* GPIO50 */
#define PIN_CS   3u /* GPIO51 */

/* Saved originals live in p->engine[]:
 *   engine[0..3] = original INTR_CFG for GPIO48..51
 *   engine[4..7] = original CFG      for GPIO48..51
 *   engine[8]    = original CFG      for GPIO162 (IRQ)
 *   engine[9..12]= original IO_OUT   for GPIO48..51
 *   engine[13]   = original INTR_CFG for GPIO162 (IRQ)
 */
#define TLMM_INTR_STATUS_OFFSET 0x0cu
#define TLMM_IRQ_EDGE_NEG_RAW   0x1au /* RAW_STATUS_EN(16)|EDGE_NEG(8)|POL(2)|EN(0) */
uint32_t elden_touch_shared_gcc_contract(void){return 2;}

static uint32_t rd(EldenTouchPlatform *p,enum EldenTouchSpace space,uint32_t reg){
    return p->io.read(p->io.context,space,reg);
}
static void wr(EldenTouchPlatform *p,enum EldenTouchSpace space,uint32_t reg,uint32_t value){
    p->io.write(p->io.context,space,reg,value);
}
static void delay(EldenTouchPlatform *p,unsigned us){
    p->io.delay(p->io.context,us);
}
static int fail(EldenTouchPlatform *p,int error,bool quarantine){
    p->error=error;p->quarantined|=quarantine;return error;
}
static uint32_t tlmm_base_cfg(uint32_t old_cfg){
    return (old_cfg&0xfffffc00u)|((old_cfg<<1)&0x1000u);
}
static bool pin_ok(uint32_t cfg,bool output){
    uint32_t expected=output?TLMM_OE_BIT:0u;
    if((cfg&TLMM_VERIFY_MASK)!=expected)return false;
    if((cfg&TLMM_EGPIO_MASK)==TLMM_EGPIO_BLOCKED)return false;
    return true;
}

/* ~104 ns half-clock delay (2 ticks of 19.2 MHz CNTPCT_EL0) -> ~4.8 MHz SPI. */
static inline void bb_half_clock(void){
#if defined(__aarch64__) || defined(__arm64__)
    uint64_t start=0,now=0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(start));
    for(unsigned spin=0;spin<128u;spin++){
        __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(now));
        if(now-start>=2ull)break;
    }
#else
    for(volatile unsigned spin=0;spin<32u;spin++){}
#endif
}

int elden_touch_platform_release(EldenTouchPlatform *p){
    if(!p||!p->io.read||!p->io.write||!p->io.delay)return GENI_ERR_PARAM;
    if(p->quarantined)return GENI_ERR_IO;
    if(p->touched_pins){
        for(unsigned i=0;i<4u;i++){
            uint32_t base=i*ELDEN_TOUCH_GPIO_STRIDE;
            wr(p,EldenTouchPins,base+TLMM_INTR_CFG_OFFSET,p->engine[i]);
            wr(p,EldenTouchPins,base+TLMM_IN_OUT_OFFSET,p->engine[9u+i]);
            wr(p,EldenTouchPins,base+TLMM_CFG_OFFSET,p->engine[4u+i]);
        }
        wr(p,EldenTouchIrq,TLMM_INTR_CFG_OFFSET,p->engine[13u]);
        wr(p,EldenTouchIrq,TLMM_CFG_OFFSET,p->engine[8u]);
        p->touched_pins=false;
    }
    p->acquired=false;
    return 0;
}

int elden_touch_platform_acquire(EldenTouchPlatform *p){
    if(!p||!p->io.read||!p->io.write||!p->io.delay||p->acquired||p->quarantined)return GENI_ERR_PARAM;
    p->stage=1;p->error=0;

    for(unsigned i=0;i<4u;i++){
        uint32_t base=i*ELDEN_TOUCH_GPIO_STRIDE;
        p->engine[4u+i]=rd(p,EldenTouchPins,base+TLMM_CFG_OFFSET);
        p->engine[9u+i]=rd(p,EldenTouchPins,base+TLMM_IN_OUT_OFFSET)&TLMM_IO_OUT_BIT;
        p->engine[i]=rd(p,EldenTouchPins,base+TLMM_INTR_CFG_OFFSET);
        p->pin[i]=p->engine[4u+i];
    }
    p->engine[8u]=rd(p,EldenTouchIrq,TLMM_CFG_OFFSET);
    p->engine[13u]=rd(p,EldenTouchIrq,TLMM_INTR_CFG_OFFSET);
    p->irq_pin=p->engine[8u];

    p->stage=2;
    p->touched_pins=true;

    /* Step 1: switch GPIO48..51 to mux=0 input, claim EGPIO if present, mask pin IRQs. */
    const uint32_t drv[4]={TLMM_DRV_6MA,TLMM_DRV_4MA,TLMM_DRV_6MA,TLMM_DRV_4MA};
    for(unsigned i=0;i<4u;i++){
        uint32_t base=i*ELDEN_TOUCH_GPIO_STRIDE;
        wr(p,EldenTouchPins,base+TLMM_CFG_OFFSET,tlmm_base_cfg(p->engine[4u+i])|drv[i]);
        wr(p,EldenTouchPins,base+TLMM_INTR_CFG_OFFSET,p->engine[i]&TLMM_INTR_CLEAR_MASK);
    }

    /* Step 2: pre-drive idle SPI Mode 0 levels (CS=1, CLK=0, MOSI=0) before OE=1. */
    wr(p,EldenTouchPins,PIN_CS*ELDEN_TOUCH_GPIO_STRIDE+TLMM_IN_OUT_OFFSET,TLMM_IO_OUT_BIT);
    wr(p,EldenTouchPins,PIN_CLK*ELDEN_TOUCH_GPIO_STRIDE+TLMM_IN_OUT_OFFSET,0u);
    wr(p,EldenTouchPins,PIN_MOSI*ELDEN_TOUCH_GPIO_STRIDE+TLMM_IN_OUT_OFFSET,0u);

    /* Step 3: enable output on CS, CLK, MOSI; configure IRQ GPIO162 as mux=0 input. */
    wr(p,EldenTouchPins,PIN_CS*ELDEN_TOUCH_GPIO_STRIDE+TLMM_CFG_OFFSET,
       tlmm_base_cfg(p->engine[4u+PIN_CS])|TLMM_OE_BIT|TLMM_DRV_4MA);
    wr(p,EldenTouchPins,PIN_CLK*ELDEN_TOUCH_GPIO_STRIDE+TLMM_CFG_OFFSET,
       tlmm_base_cfg(p->engine[4u+PIN_CLK])|TLMM_OE_BIT|TLMM_DRV_6MA);
    wr(p,EldenTouchPins,PIN_MOSI*ELDEN_TOUCH_GPIO_STRIDE+TLMM_CFG_OFFSET,
       tlmm_base_cfg(p->engine[4u+PIN_MOSI])|TLMM_OE_BIT|TLMM_DRV_4MA);
    wr(p,EldenTouchIrq,TLMM_CFG_OFFSET,tlmm_base_cfg(p->engine[8u])|TLMM_DRV_8MA);

    /* Step 4: readback verification (matches ErhaiTouch GPIO mux/direction check). */
    p->stage=3;
    for(unsigned i=0;i<4u;i++){
        p->pin[i]=rd(p,EldenTouchPins,i*ELDEN_TOUCH_GPIO_STRIDE+TLMM_CFG_OFFSET);
    }
    p->irq_pin=rd(p,EldenTouchIrq,TLMM_CFG_OFFSET);

    if(!pin_ok(p->pin[PIN_MISO],false)||!pin_ok(p->pin[PIN_MOSI],true)||
       !pin_ok(p->pin[PIN_CLK],true)||!pin_ok(p->pin[PIN_CS],true)||
       !pin_ok(p->irq_pin,false)){
        return fail(p,GENI_ERR_IO,false);
    }

    /* Configure GPIO162 falling-edge raw-status latch (exact ErhaiTouch 0x1a). */
    wr(p,EldenTouchIrq,TLMM_INTR_CFG_OFFSET,(p->engine[13u]&~0x1fu)|TLMM_IRQ_EDGE_NEG_RAW);
    wr(p,EldenTouchIrq,TLMM_INTR_STATUS_OFFSET,0u);

    p->spi.info.protocol=GENI_PROTO_SPI;
    p->spi.info.geni_status=0x42425350u; /* 'BBSP' = TLMM bit-bang SPI */
    p->spi.info.if_disable=0;
    p->spi.info.fifo_disabled=0;
    p->spi.info.fifo_width_bits=32;
    p->spi.info.tx_fifo_depth=16;
    p->acquired=true;
    p->stage=5;
    return 0;
}

int elden_touch_platform_activate_dma(EldenTouchPlatform *p){
    (void)p;
    return GENI_ERR_IO;
}

int elden_touch_platform_transfer(EldenTouchPlatform *p,const uint8_t *tx,uint8_t *rx,size_t size){
    if(!p||!p->acquired||p->quarantined||(!tx&&!rx)||!size)return GENI_ERR_PARAM;

    const uint32_t miso_io=PIN_MISO*ELDEN_TOUCH_GPIO_STRIDE+TLMM_IN_OUT_OFFSET;
    const uint32_t mosi_io=PIN_MOSI*ELDEN_TOUCH_GPIO_STRIDE+TLMM_IN_OUT_OFFSET;
    const uint32_t clk_io =PIN_CLK *ELDEN_TOUCH_GPIO_STRIDE+TLMM_IN_OUT_OFFSET;
    const uint32_t cs_io  =PIN_CS  *ELDEN_TOUCH_GPIO_STRIDE+TLMM_IN_OUT_OFFSET;

    /* Assert CS low, wait 2 us (matches ErhaiTouch). */
    wr(p,EldenTouchPins,cs_io,0u);
    delay(p,2u);

    for(size_t i=0;i<size;i++){
        uint8_t out=tx?tx[i]:0u;
        uint8_t in=0u;
        for(unsigned bit=0;bit<8u;bit++){
            wr(p,EldenTouchPins,mosi_io,(out&0x80u)?TLMM_IO_OUT_BIT:0u);
            bb_half_clock();
            wr(p,EldenTouchPins,clk_io,TLMM_IO_OUT_BIT);
            bb_half_clock();
            uint32_t sample=rd(p,EldenTouchPins,miso_io)&TLMM_IO_IN_BIT;
            in=(uint8_t)((in<<1)|sample);
            wr(p,EldenTouchPins,clk_io,0u);
            out=(uint8_t)(out<<1);
        }
        if(rx)rx[i]=in;
    }

    bb_half_clock();
    /* Deassert CS high, wait 2 us (matches ErhaiTouch). */
    wr(p,EldenTouchPins,cs_io,TLMM_IO_OUT_BIT);
    delay(p,2u);
    return 0;
}
