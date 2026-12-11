#pragma once

#include <stdint.h>

enum { BROOK_HIDDEN_CALLBACK_MS = 250 };

struct brook_frame_visibility {
    uint64_t incarnation, commit;
    int occluded;
};

static inline void brook_frame_visibility_bind(struct brook_frame_visibility *v,uint64_t incarnation){
    if(v->incarnation!=incarnation)*v=(struct brook_frame_visibility){.incarnation=incarnation};
}

/* Return true on the first reveal, including a new presentation of an offer
 * that had already been presented before the window was covered. */
static inline int brook_frame_visibility_update(struct brook_frame_visibility *v,
        uint64_t incarnation,uint64_t commit,int occluded){
    if(!incarnation || v->incarnation!=incarnation || commit<v->commit)return 0;
    const int reveal=v->occluded && !occluded;
    *v=(struct brook_frame_visibility){incarnation,commit,occluded};
    return reveal;
}

static inline int brook_hidden_callback_due(uint32_t *started,uint32_t now){
    if(!*started){*started=now?now:1;return 0;}
    if((int32_t)(now-*started)<BROOK_HIDDEN_CALLBACK_MS)return 0;
    *started=now?now:1;
    return 1;
}
