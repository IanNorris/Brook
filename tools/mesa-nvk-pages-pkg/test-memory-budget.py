#!/usr/bin/env python3
"""Run actual patched Mesa budget/query functions against deterministic ioctl fixtures."""
import argparse
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('mesa_source', type=Path)
parser.add_argument('--cc', default='cc')
args = parser.parse_args()
patch = Path(__file__).with_name('brook-memory-budget.patch').resolve()


def function(text, name):
    match = re.search(r'(?m)^' + re.escape(name) + r'\(', text)
    assert match, name
    start = text.rfind('\n', 0, match.start() - 1) + 1
    opening = text.index('{', match.end())
    depth = 1
    cursor = opening + 1
    while depth:
        depth += (text[cursor] == '{') - (text[cursor] == '}')
        cursor += 1
    return text[start:cursor]


with tempfile.TemporaryDirectory(prefix='brook-nvk-budget-') as directory:
    work = Path(directory)
    for name in re.findall(r'^--- a/(.+)$', patch.read_text(), re.M):
        dest = work / name
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(args.mesa_source / name, dest)
    subprocess.run(['patch', '--quiet', '-p1', '-i', str(patch)], cwd=work, check=True)
    ws = (work / 'src/nouveau/winsys/nouveau_device.c').read_text()
    pd = (work / 'src/nouveau/vulkan/nvk_physical_device.c').read_text()
    pdev = (work / 'src/nouveau/vulkan/nvkmd/nouveau/nvkmd_nouveau_pdev.c').read_text()
    assert '.has_get_vram_used = nouveau_ws_device_vram_used(ws_dev) != UINT64_MAX' in pdev
    assert '.has_get_visible_available = nouveau_ws_device_visible_available(ws_dev) != UINT64_MAX' in pdev
    assert '(nvkmd->kmd_info.has_get_visible_available ||' in pd
    prelude = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define NOUVEAU_GETPARAM_VRAM_USED 19
#define NV_DEVICE_TYPE_SOC 1
#define MIN2(a,b) ((a)<(b)?(a):(b))
#define ROUND_DOWN_TO(a,b) ((a)&~((uint64_t)(b)-1))
#define p_atomic_read(p) (*(p))
#define VKAPI_ATTR
#define VKAPI_CALL
#define VK_MAX_MEMORY_HEAPS 16
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT 1
#define VK_FROM_HANDLE(type,name,value) struct type *name = value
#define vk_foreach_struct(ext,head) for(struct extension *ext=(void*)(head);ext;ext=ext->pNext)
#define vk_debug_ignored_stype(type) assert(!"unexpected extension")
struct nouveau_ws_device { int fd; struct {int type;} info; };
static uint64_t fixture_used, fixture_visible;
static bool fail_used, fail_visible;
static int nouveau_ws_param(int fd,uint64_t key,uint64_t* value) {
    (void)fd;
    if(key==NOUVEAU_GETPARAM_VRAM_USED) { *value=fixture_used; return fail_used?-1:0; }
    assert(key==0x42524f4f4b000001ull); *value=fixture_visible; return fail_visible?-1:0;
}
struct nvkmd_pdev;
struct ops {uint64_t(*get_visible_available)(struct nvkmd_pdev*);};
struct nvkmd_pdev {struct ops* ops;};
static uint64_t nvkmd_pdev_get_vram_used(struct nvkmd_pdev* p) {(void)p;return fail_used?UINT64_MAX:fixture_used;}
static uint64_t visible_query(struct nvkmd_pdev* p) {(void)p;return fail_visible?UINT64_MAX:fixture_visible;}
struct nvk_physical_device;
struct nvk_memory_heap {uint64_t size,used;uint32_t flags;uint64_t(*available)(struct nvk_physical_device*);};
typedef struct {uint64_t size;uint32_t flags;} VkMemoryHeap;
typedef struct {uint32_t propertyFlags,heapIndex;} VkMemoryType;
struct nvk_physical_device {struct nvkmd_pdev* nvkmd;struct {uint64_t vram_size_B,bar_size_B;} info;uint8_t mem_heap_count,mem_type_count;struct nvk_memory_heap mem_heaps[16];VkMemoryType mem_types[16];};
typedef struct nvk_physical_device* VkPhysicalDevice;
struct extension {int sType;struct extension* pNext;};
typedef struct {int sType;void* pNext;uint64_t heapBudget[16],heapUsage[16];} VkPhysicalDeviceMemoryBudgetPropertiesEXT;
typedef struct {void* pNext;struct {int memoryHeapCount,memoryTypeCount;VkMemoryHeap memoryHeaps[16];VkMemoryType memoryTypes[16];} memoryProperties;} VkPhysicalDeviceMemoryProperties2;
'''
    functions = '\n'.join([function(ws, 'nouveau_ws_device_visible_available'), function(ws, 'nouveau_ws_device_vram_used'), function(pd, 'nvk_get_visible_heap_available'), function(pd, 'nvk_get_vram_heap_available'), function(pd, 'nvk_GetPhysicalDeviceMemoryProperties2')])
    main = r'''
int main(void) {
    struct nouveau_ws_device ws={0};
    assert(nouveau_ws_device_vram_used(&ws)==0);
    assert(nouveau_ws_device_visible_available(&ws)==0);
    fail_used=fail_visible=true;
    assert(nouveau_ws_device_vram_used(&ws)==UINT64_MAX);
    assert(nouveau_ws_device_visible_available(&ws)==UINT64_MAX);
    struct ops ops={visible_query};struct nvkmd_pdev kmd={&ops};
    const uint64_t M=1ull<<20;
    struct nvk_physical_device p={.nvkmd=&kmd,.info={8*M,4*M},.mem_heap_count=2};
    assert(nvk_get_vram_heap_available(&p)==0 && nvk_get_visible_heap_available(&p)==0);
    fail_used=fail_visible=false;fixture_used=2*M;fixture_visible=2*M;
    p.mem_heaps[0]=(struct nvk_memory_heap){8*M,M,1,nvk_get_vram_heap_available};
    p.mem_heaps[1]=(struct nvk_memory_heap){4*M,M,1,nvk_get_visible_heap_available};
    VkPhysicalDeviceMemoryBudgetPropertiesEXT budget={.sType=1};
    VkPhysicalDeviceMemoryProperties2 props={.pNext=&budget};
    nvk_GetPhysicalDeviceMemoryProperties2(&p,&props);
    assert(budget.heapUsage[0]==M && budget.heapUsage[1]==M);
    assert(budget.heapBudget[0]==6*M && budget.heapBudget[1]==2*M);
    assert(budget.heapBudget[2]==0 && budget.heapUsage[2]==0);
    fixture_used=0;fixture_visible=4*M;
    nvk_GetPhysicalDeviceMemoryProperties2(&p,&props);
    assert(budget.heapBudget[0]==7*M && budget.heapBudget[1]==3*M);
    fixture_used=9*M;fixture_visible=5*M;
    assert(nvk_get_vram_heap_available(&p)==0 && nvk_get_visible_heap_available(&p)==4*M);
    p.mem_heaps[1].available=NULL; // unsupported private query keeps stock BAR estimate
    nvk_GetPhysicalDeviceMemoryProperties2(&p,&props);
    assert(budget.heapBudget[1]==3*M);
    puts("NVK_BUDGET_SOURCE_PASS truthful_zero ioctl_error general_and_bar process_usage clamp stock_bar_fallback");
}
'''
    c = work / 'budget.c'
    c.write_text(prelude + functions + main)
    subprocess.run([args.cc, '-std=c11', '-Wall', '-Wextra', '-Werror', str(c), '-o', str(work / 'budget')], check=True)
    subprocess.run([str(work / 'budget')], check=True)
