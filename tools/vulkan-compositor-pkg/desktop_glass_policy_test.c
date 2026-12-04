#include <assert.h>
#include "desktop_glass_policy.h"

int main(void)
{
    struct DesktopGlassPolicy policy={0};
    assert(!desktop_glass_policy_full_draw(&policy,false));
    desktop_glass_policy_request(&policy,true,true);
    const uint64_t boot=policy.blur_revision;
    assert(policy.latch_requested && !policy.blur_handoff_ns);

    /* Capability advertisement without a real blur draw cannot verify On. */
    desktop_glass_policy_handoff(&policy,boot,true,true,true,false,1);
    assert(!policy.blur_handoff_ns && !desktop_glass_policy_full_draw(&policy,true));
    desktop_glass_policy_handoff(&policy,boot,false,true,true,true,2);
    assert(!policy.blur_handoff_ns);
    desktop_glass_policy_handoff(&policy,boot,true,true,true,true,3);
    assert(policy.blur_handoff_ns==3);
    assert(desktop_glass_policy_frame_marker(&policy,41,true,true,true,true)==41);
    assert(!desktop_glass_policy_frame_marker(&policy,41,false,true,true,true));
    assert(!desktop_glass_policy_frame_marker(&policy,41,true,false,true,true));
    assert(!desktop_glass_policy_frame_marker(&policy,41,true,true,true,false));
    assert(!desktop_glass_policy_full_draw(&policy,true)); // Continuation alone does not demand a draw.
    assert(desktop_glass_policy_partial_material(true,false,true)); // damage outside an eligible tile
    assert(desktop_glass_policy_partial_material(true,true,true));
    assert(!desktop_glass_policy_partial_material(true,true,false)); // at least one tile fell back
    assert(!desktop_glass_policy_partial_material(true,false,false));
    assert(desktop_glass_policy_partial_material(false,false,false));
    assert(!desktop_glass_policy_partial_material(false,true,true));
    desktop_glass_policy_request(&policy,true,false);
    assert(!policy.latch_requested && policy.blur_revision==boot && policy.blur_handoff_ns==3);

    /* Losing the atlas invalidates the earlier receipt and requires one full
     * composition when the effective blur mode changes. */
    desktop_glass_policy_blur_unavailable(&policy);
    assert(!policy.blur_handoff_ns && desktop_glass_policy_full_draw(&policy,false));
    desktop_glass_policy_handoff(&policy,boot,true,true,false,false,4);
    assert(!policy.blur_handoff_ns && !desktop_glass_policy_full_draw(&policy,false));
    assert(desktop_glass_policy_full_draw(&policy,true));

    /* A failed or partial replacement cannot discharge a user's request. */
    desktop_glass_policy_request(&policy,false,false);
    const uint64_t off=policy.blur_revision;
    assert(off>boot && desktop_glass_policy_full_draw(&policy,false));
    desktop_glass_policy_handoff(&policy,boot,true,true,true,true,5);
    desktop_glass_policy_handoff(&policy,off,false,true,false,false,6);
    assert(policy.repaint_owed && !policy.blur_handoff_ns);
    desktop_glass_policy_handoff(&policy,off,true,false,false,false,7);
    assert(!policy.blur_handoff_ns && !desktop_glass_policy_full_draw(&policy,false));
    desktop_glass_policy_handoff(&policy,off,true,true,false,true,8);
    assert(!policy.blur_handoff_ns);
    desktop_glass_policy_handoff(&policy,off,true,true,false,false,9);
    assert(policy.blur_handoff_ns==9 && !desktop_glass_policy_full_draw(&policy,false));

    desktop_glass_policy_request(&policy,true,true);
    assert(policy.latch_requested && !policy.blur_handoff_ns && desktop_glass_policy_full_draw(&policy,false));
    desktop_glass_policy_handoff(&policy,policy.blur_revision,true,true,false,false,10);
    assert(!policy.blur_handoff_ns && !desktop_glass_policy_full_draw(&policy,false));
}
