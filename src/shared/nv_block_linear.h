#pragma once
#include <stdint.h>

/* The layer's buffer is NVIDIA block-linear as NVK on Turing lays out a colour target
 * (DRM_FORMAT_MOD_NVIDIA_BLOCK_LINEAR_2D: no compression, desktop sector layout, GOB kind
 * version 2, PTE kind 0x06). Bits 8..11 carry log2 of the block height in GOBs (0..5).
 * A block is one 64-byte, 8-row GOB wide; stride is the producer's row pitch in pixels and
 * words covers whole blocks. Not combined with the Intel tilings. Version 3 only. */
#define BROOK_GPU_WINDOW_LAYER_NV_BLOCK 8u
#define BROOK_GPU_WINDOW_LAYER_NV_HEIGHT_SHIFT 8u
#define BROOK_GPU_WINDOW_LAYER_NV_HEIGHT_MASK (0xfu<<BROOK_GPU_WINDOW_LAYER_NV_HEIGHT_SHIFT)
#define BROOK_DRM_MOD_NV_TURING_BLOCK(heightLog2) \
    ((uint64_t)((heightLog2)&0xfu)|(1ull<<4)|(0x06ull<<12)|(2ull<<20)|(1ull<<22)|(0x03ull<<56))
static inline uint32_t brook_gpu_window_layer_nv_height(uint32_t flags){
    return (flags&BROOK_GPU_WINDOW_LAYER_NV_HEIGHT_MASK)>>BROOK_GPU_WINDOW_LAYER_NV_HEIGHT_SHIFT;
}
/* Layer flags for an NVIDIA modifier this wire can carry, or 0. */
static inline uint32_t brook_gpu_window_nv_layer_flags(uint64_t modifier){
    for(uint32_t h=0;h<=5;++h)if(modifier==BROOK_DRM_MOD_NV_TURING_BLOCK(h))
        return BROOK_GPU_WINDOW_LAYER_NV_BLOCK|(h<<BROOK_GPU_WINDOW_LAYER_NV_HEIGHT_SHIFT);
    return 0;
}
/* Bytes of a one-level block-linear surface: blocks of 64 bytes by 8<<h rows, h clamped to the
 * surface as NVK (NIL Tiling::clamp) lays out a modifier image shorter than one block. */
static inline uint32_t brook_gpu_window_nv_effective_height(uint32_t height,uint32_t heightLog2){
    const uint32_t gobRows=height/8u+(height%8u!=0);
    uint32_t h=0;
    while(h<heightLog2 && (1u<<h)<gobRows)++h;
    return h;
}
static inline uint64_t brook_gpu_window_nv_block_bytes(uint32_t width,uint32_t height,uint32_t heightLog2){
    heightLog2=brook_gpu_window_nv_effective_height(height,heightLog2);
    const uint64_t rows=8ull<<heightLog2,across=((uint64_t)width*4u+63u)/64u,down=((uint64_t)height+rows-1u)/rows;
    return across*down*(512ull<<heightLog2);
}
/* The CE uses the producer's tightly GOB-aligned pitch to address a full 2D image. */
static inline uint64_t brook_gpu_window_nv_fullscreen_bytes(uint32_t width,uint32_t height,uint32_t pitch,uint64_t modifier){
    if(!width || width>8192 || !height || height>8192 || pitch!=((width*4u+63u)&~63u) ||
       !brook_gpu_window_nv_layer_flags(modifier))return 0;
    return brook_gpu_window_nv_block_bytes(width,height,(uint32_t)(modifier&0xfu));
}
