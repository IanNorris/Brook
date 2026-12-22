{ pkgs ? import ../../nix/nixpkgs.nix {} }:
pkgs.stdenv.mkDerivation {
  pname = "brook-vulkan-compositor";
  version = "0.1";
  src = ./.;
  nativeBuildInputs = [ pkgs.glslang pkgs.python3 ];
  buildInputs = [ pkgs.vulkan-headers pkgs.vulkan-loader ];
  buildPhase = ''
    cp ${../../src/shared/gpu_output_abi.h} gpu_output_abi.h
    cp ${../../src/shared/brook_frame_stamps.h} brook_frame_stamps.h
    cp ${../../src/shared/brook_outputs.h} brook_outputs.h
    cp ${../../src/shared/desktop_layers_abi.h} desktop_layers_abi.h
    cp ${../../src/shared/brook_desktop_wire.h} brook_desktop_wire.h
    cp ${../../src/shared/gpu_buffer_abi.h} gpu_buffer_abi.h
    cp ${../../src/shared/gpu_window_source_abi.h} gpu_window_source_abi.h
    cp ${../../src/shared/gpu_window_channel.h} gpu_window_channel.h
    cp ${../../src/shared/nv_block_linear.h} nv_block_linear.h
    cp ${../../src/shared/intel_tiling.h} intel_tiling.h
    cp ${../../scripts/workloads/intel_cpu_try_probe.c} intel_cpu_try_probe.c
    cp ${../../scripts/workloads/intel_sdl_same_title_probe.c} intel_sdl_same_title_probe.c
    cp ${../../scripts/workloads/desktop_pair_pixel_probe.c} desktop_pair_pixel_probe.c
    cp ${../../src/shared/wm_window_state.h} wm_window_state.h
    cp ${../../src/shared/brook_notification.h} brook_notification.h
    cp ${../../src/shared/brook_debug_frame.h} brook_debug_frame.h
    cp ${../../src/shared/brook_theme.h} brook_theme.h
    cp ${../../src/shared/brook_rain_preferences.h} brook_rain_preferences.h
    cp ${../../src/shared/brook_weather_preferences.h} brook_weather_preferences.h
    cp ${../../src/shared/brook_motion_gesture.h} brook_motion_gesture.h
    cp ${../../src/shared/brook_glass_body.h} brook_glass_body.h
    cp ${../../src/shared/brook_experience_config.h} brook_experience_config.h
    cp ${../../src/shared/brook_chrome_shadow.h} brook_chrome_shadow.h
    glslangValidator -V --target-env vulkan1.1 composite.comp -o composite.spv
    glslangValidator -V --target-env vulkan1.1 -DBROOK_EXTERNAL_SOURCE=1 composite.comp -o composite_external.spv
    glslangValidator -V --target-env vulkan1.1 -DBROOK_MULTI_SOURCE=1 composite.comp -o composite_multi.spv
    glslangValidator -V --target-env vulkan1.1 -DBROOK_MULTI_SOURCE=1 -DBROOK_EXTERNAL_OUTPUT=1 composite.comp -o composite_output.spv
    glslangValidator -V --target-env vulkan1.1 graphics_layers.frag -o graphics_layers.spv
    glslangValidator -V --target-env vulkan1.1 graphics_scene.frag -o graphics_scene.spv
    glslangValidator -V --target-env vulkan1.1 graphics_pass.vert -o graphics_pass_vertex.spv
    glslangValidator -V --target-env vulkan1.1 quad.vert -o quad_vertex.spv
    glslangValidator -V --target-env vulkan1.1 quad.frag -o quad_fragment.spv
    glslangValidator -V --target-env vulkan1.1 -DBROOK_QUAD_BLUR=1 quad.frag -o quad_blur.spv
    glslangValidator -V --target-env vulkan1.1 -DBROOK_BACKDROP_CAPTURE=1 quad_backdrop.frag -o quad_backdrop_capture.spv
    glslangValidator -V --target-env vulkan1.1 quad_backdrop.frag -o quad_backdrop_filter.spv
    for mode in AIR CAP BURST; do
      glslangValidator -V --target-env vulkan1.1 -DSNOW_$mode=1 snow_draw.vert -o snow_$mode.vert.spv
      glslangValidator -V --target-env vulkan1.1 -DSNOW_$mode=1 snow_draw.frag -o snow_$mode.frag.spv
    done
    python3 - <<'PY'
    import struct
    from pathlib import Path
    data = Path('composite.spv').read_bytes()
    words = struct.unpack('<' + 'I' * (len(data) // 4), data)
    Path('compositor_spv.h').write_text('static const uint32_t compositorCode[] = {\n' +
        ',\n'.join('0x%08xu' % word for word in words) + '\n};\n')
    data = Path('composite_external.spv').read_bytes()
    words = struct.unpack('<' + 'I' * (len(data) // 4), data)
    Path('compositor_external_spv.h').write_text('static const uint32_t compositorExternalCode[] = {\n' +
        ',\n'.join('0x%08xu' % word for word in words) + '\n};\n')
    data = Path('composite_multi.spv').read_bytes()
    words = struct.unpack('<' + 'I' * (len(data) // 4), data)
    Path('compositor_multi_spv.h').write_text('static const uint32_t compositorMultiCode[] = {\n' +
        ',\n'.join('0x%08xu' % word for word in words) + '\n};\n')
    data = Path('composite_output.spv').read_bytes()
    words = struct.unpack('<' + 'I' * (len(data) // 4), data)
    Path('compositor_output_spv.h').write_text('static const uint32_t compositorOutputCode[] = {\n' +
        ',\n'.join('0x%08xu' % word for word in words) + '\n};\n')
    text = ""
    for name,symbol in (('graphics_pass_vertex','graphicsVertexCode'),('graphics_scene','graphicsFragmentCode')):
        data = Path(name+'.spv').read_bytes()
        words = struct.unpack('<'+'I'*(len(data)//4),data)
        text += 'static const uint32_t '+symbol+'[] = {\n'+',\n'.join('0x%08xu' % word for word in words)+'\n};\n'
    Path('graphics_pass_spv.h').write_text(text)
    text = ""
    for name,symbol in (('quad_vertex','quadVertexCode'),('quad_fragment','quadFragmentCode'),('quad_blur','quadBlurCode'),
                        ('quad_backdrop_capture','quadBackdropCaptureCode'),('quad_backdrop_filter','quadBackdropFilterCode')):
        data = Path(name+'.spv').read_bytes()
        words = struct.unpack('<'+'I'*(len(data)//4),data)
        text += 'static const uint32_t '+symbol+'[] = {\n'+',\n'.join('0x%08xu' % word for word in words)+'\n};\n'
    Path('quad_pass_spv.h').write_text(text)
    text = ""
    for mode in ('AIR', 'CAP', 'BURST'):
        for stage,suffix in (('vert','Vertex'),('frag','Fragment')):
            data = Path(f'snow_{mode}.{stage}.spv').read_bytes()
            words = struct.unpack('<' + 'I' * (len(data) // 4), data)
            text += 'static const uint32_t snow'+mode+suffix+'[] = {\n'+',\n'.join('0x%08xu' % word for word in words)+'\n};\n'
    Path('snow_pass_spv.h').write_text(text)
    PY
    $CC -std=c11 -O2 -Wall -Wextra -Werror -c renderer.c -o renderer.o
    $CC -std=c11 -O2 -Wall -Wextra -Werror intel_sdl_same_title_probe.c -ldl -o brook-same-title-gpu-probe
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_pair_pixel_probe.c -o brook-pair-pixel-probe
    $CC -std=c11 -O2 -Wall -Wextra -Werror -c graphics_image.c -o graphics_image.o
    $CC -std=c11 -O2 -Wall -Wextra -Werror -c graphics_pass.c -o graphics_pass.o
    $CC -std=c11 -O2 -Wall -Wextra -Werror -c quad_pass.c -o quad_pass.o
    $CC -std=c11 -O2 -Wall -Wextra -Werror glass_rain_test.c -lm -o brook-glass-rain-test
    ./brook-glass-rain-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_snow_test.c -lm -o brook-desktop-snow-test
    ./brook-desktop-snow-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_snow_enable_test.c -o brook-desktop-snow-enable-test
    ./brook-desktop-snow-enable-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror brook_rain_tune.c -lm -o brook-rain-tune
    BROOK_RAIN_PARAMS=$PWD/rain-params.test ./brook-rain-tune set speed=2 glint=0.5
    test "$(BROOK_RAIN_PARAMS=$PWD/rain-params.test ./brook-rain-tune get | grep -c -e '^speed=2$' -e '^glint=0.5$' -e '=1$')" = 15
    BROOK_RAIN_PARAMS=$PWD/rain-params.test ./brook-rain-tune reset
    test ! -e rain-params.test
    $CC -std=c11 -O2 -Wall -Wextra -Werror glass_snow_tune_test.c -o brook-glass-snow-tune-test
    ./brook-glass-snow-tune-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror brook_snow_tune.c -o brook-snow-tune
    python3 brook_snow_tune_test.py "$PWD/brook-snow-tune"
    $CC -std=c11 -O2 -Wall -Wextra -Werror quad_plan_test.c -o brook-quad-plan-test
    ./brook-quad-plan-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror quad_upload_damage_test.c -o brook-quad-upload-damage-test
    ./brook-quad-upload-damage-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_track_test.c -o brook-desktop-track-test
    ./brook-desktop-track-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror graphics_layers_test.c -o brook-graphics-layers-test
    ./brook-graphics-layers-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_graphics_damage_test.c -o brook-desktop-graphics-damage-test
    ./brook-desktop-graphics-damage-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_head_damage_test.c -o brook-desktop-head-damage-test
    ./brook-desktop-head-damage-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror import_cache_test.c -lvulkan -o brook-import-cache-test
    ./brook-import-cache-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror -c surface.c -o surface.o
    $AR rcs libbrook-vulkan-compositor.a renderer.o surface.o graphics_image.o graphics_pass.o quad_pass.o
    $CC -std=c11 -O2 -Wall -Wextra -Werror renderer_test.c renderer.o -lvulkan -o brook-vulkan-compositor-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror renderer_timeout_test.c renderer.o -lvulkan -o brook-vulkan-timeout-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror external_renderer_test.c renderer.o -lvulkan -o brook-vulkan-external-compositor-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror cross_process_renderer_test.c renderer.o -lvulkan -o brook-vulkan-cross-process-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror gpu_window_channel_test.c -o brook-gpu-window-channel-test
    ./brook-gpu-window-channel-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_gpu_channel_test.c -o brook-desktop-gpu-channel-test
    ./brook-desktop-gpu-channel-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_async_source_barrier_test.c -o brook-desktop-async-source-barrier-test
    ./brook-desktop-async-source-barrier-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_stats_test.c -o brook-desktop-stats-test
    ./brook-desktop-stats-test > desktop-stats-sample.json
    python3 -c 'import json,sys; d=json.load(open(sys.argv[1])); assert d["schema"]=="brook-desktop-stats/1" and len(d["windows"])==16 and d["pipeline"]["depth"]==2 and d["full_forced"]["in_flight"]==1' desktop-stats-sample.json
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_pipeline_test.c -o brook-desktop-pipeline-test
    ./brook-desktop-pipeline-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror multi_renderer_test.c renderer.o surface.o -lvulkan -o brook-vulkan-multi-compositor-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror async_pair_test.c renderer.o -lvulkan -o brook-vulkan-async-pair-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_chrome_bench.c renderer.o -lvulkan -o brook-desktop-chrome-bench
    $CC -std=c11 -O2 -Wall -Wextra -Werror intel_cpu_try_probe.c -o brook-intel-cpu-try-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror surface_test.c renderer.o surface.o -lvulkan -o brook-vulkan-surface-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_layers_test.c -o brook-desktop-layers-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_source_commit_test.c -o brook-desktop-source-commit-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_capture_timing.c -o brook-desktop-capture-timing
    $CC -std=c11 -O2 -Wall -Wextra -Werror -Wno-misleading-indentation desktop_caret_test.c -o brook-desktop-caret-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_supervisor.c -o brook-desktop-supervisor
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_SERIAL=1 desktop_supervisor.c -o brook-desktop-supervisor-serial
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_TEST_LATE_FENCE=1 desktop_supervisor.c -o brook-desktop-supervisor-test-late-fence
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_TEST_BLOCKED_FENCE=1 desktop_supervisor.c -o brook-desktop-supervisor-test-blocked-fence
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_TEST_CHROME_SPANS=1 desktop_supervisor.c -o brook-desktop-supervisor-test-chrome-spans
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_TEST_GPU_SOURCE=1 desktop_supervisor.c -o brook-desktop-supervisor-test-gpu-source
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_TEST_SELECTIVE_CAPTURE=1 desktop_supervisor.c -o brook-desktop-supervisor-test-selective-capture
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_TEST_SELECTIVE_TIMING=1 desktop_supervisor.c -o brook-desktop-supervisor-test-selective-timing
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_supervisor_restart_test.c -o brook-desktop-supervisor-restart-test
    ./brook-desktop-supervisor-restart-test
    python3 desktop_supervisor_test.py ./brook-desktop-supervisor ./brook-desktop-supervisor-serial
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_glass_policy_test.c -o brook-desktop-glass-policy-test
    ./brook-desktop-glass-policy-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_backdrop_test.c -o brook-desktop-backdrop-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_chrome_test.c -o brook-desktop-chrome-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror -Wno-misleading-indentation desktop_chrome_present_test.c -o brook-desktop-chrome-present-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_layers_vulkan_test.c renderer.o -lvulkan -o brook-desktop-layers-vulkan-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror quad_pass_host_test.c renderer.o quad_pass.o -lvulkan -lm -o brook-quad-pass-host-test
    ./brook-quad-pass-host-test --blur-layout
    $CC -std=c11 -O2 -Wall -Wextra -Werror quad_shared_cache_test.c -lvulkan -lm -o quad-shared-cache-test
    ./quad-shared-cache-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_renderer_host_test.c renderer.o graphics_image.o graphics_pass.o quad_pass.o -lvulkan -lm -o brook-desktop-renderer-host-test
    ./brook-desktop-renderer-host-test --scanout-backpressure-qa
    ./brook-desktop-renderer-host-test --client-scanout-qa
    ./brook-desktop-renderer-host-test --nv-direct-scanout-qa
    ./brook-desktop-renderer-host-test --nv-flip-trace-qa
    ./brook-desktop-renderer-host-test --nv-cursor-retry-qa
    ./brook-desktop-renderer-host-test --nv-regional-retry-qa
    ./brook-desktop-renderer-host-test --rain-stats-qa "$PWD/rain"
    ./brook-desktop-renderer-host-test --glass-policy-latch-qa
    ./brook-desktop-renderer-host-test --glass-policy-stats-qa "$PWD/glass-policy"
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_nv_body_test.c renderer.o graphics_image.o graphics_pass.o quad_pass.o -lvulkan -lm -o brook-desktop-nv-body-test
    ./brook-desktop-nv-body-test
    python3 - <<'PY'
    import json
    def rain(stage):
        with open(f"rain-{stage}.json") as stats:
            return json.load(stats)["rain"]
    def glass_policy(stage):
        with open(f"glass-policy-{stage}.json") as stats:
            return json.load(stats)["glass_policy"]
    no_material, handoff, pending, off = map(glass_policy, ("no-material", "handoff", "pending", "off"))
    assert no_material["blur_requested"] and no_material["blur_matching_full_handoff_ns"] is None
    assert handoff["blur_matching_full_handoff_ns"] == 30
    assert not pending["blur_requested"] and pending["blur_full_redraw_pending"]
    assert pending["blur_matching_full_handoff_ns"] is None and pending["latch_selected"]
    assert off["blur_matching_full_handoff_ns"] == 70 and not off["blur_full_redraw_pending"]

    unavailable, presented, paused = map(rain, ("unavailable", "presented", "paused"))
    assert unavailable["status"] == "load-unavailable" and unavailable["intensity"] is None
    assert presented["eligible_presented"] and presented["override_active"] and presented["intensity"] == 0.625
    assert paused["status"] == "fullscreen-paused" and paused["intensity"] == 0
    assert paused["override"] == "forced" and not paused["override_active"]
    PY
    ./brook-desktop-renderer-host-test --nv-timing-rate-qa 2> nv-timing-rate.log
    test "$(wc -l < nv-timing-rate.log)" -eq 12
    grep -F 'latch id=1000 latch_ready=0 latched_ready=0 deferred_unsignalled=0' nv-timing-rate.log
    grep -F 'retry id=1000 n=300 fast_release=0 early_releases=300 retry_wait_us=44000 retry_wait_max_us=17000 retry_hist=290,0,9,0,0,1,0,0' nv-timing-rate.log
    grep -F 'capture id=1000 size=7680x2160 n=300 client_us=2' nv-timing-rate.log
    grep -F 'capture id=6100 size=7680x2160 n=20' nv-timing-rate.log
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_renderer.c renderer.o graphics_image.o graphics_pass.o quad_pass.o -lvulkan -lm -o brook-desktop-renderer
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_DIAGNOSTIC_REUSE_BACKDROP=1 desktop_supervisor.c -o brook-desktop-supervisor-reuse-backdrop
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_SUPERVISOR_DIAGNOSTIC_BARE=1 desktop_supervisor.c -o brook-desktop-supervisor-bare
    $CC -std=c11 -O2 -Wall -Wextra -Werror -DBROOK_RENDER_TEST_SOURCE_CRASH=1 desktop_renderer.c renderer.o graphics_image.o graphics_pass.o quad_pass.o -lvulkan -lm -o brook-desktop-renderer-test-source-crash
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_renderer_client_test.c -o brook-desktop-renderer-client-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_present_test.c -o brook-desktop-present-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_same_title_test.c -o brook-desktop-same-title-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_opacity_present_test.c -o brook-desktop-opacity-present-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror -Wno-misleading-indentation desktop_legacy_present_test.c -o brook-desktop-legacy-present-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror -Wno-misleading-indentation desktop_occlusion_present_test.c -o brook-desktop-occlusion-present-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_damage_test.c -o brook-desktop-damage-test
    ./brook-desktop-damage-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_present_pace_test.c -o brook-desktop-present-pace-test
    ./brook-desktop-present-pace-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror glass_rain_beads_test.c -o brook-glass-rain-beads-test -lm
    ./brook-glass-rain-beads-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror glass_rain_beads_shot.c -o brook-glass-rain-beads-shot -lm
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_buffer_age_test.c -o brook-desktop-buffer-age-test
    ./brook-desktop-buffer-age-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_scanout_ring_test.c -o brook-desktop-scanout-ring-test
    ./brook-desktop-scanout-ring-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_app_present_test.c -o brook-desktop-app-present-test
    ./brook-desktop-app-present-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_overlay_cache_test.c -o brook-desktop-overlay-cache-test
    ./brook-desktop-overlay-cache-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_shell_opaque_test.c -o brook-desktop-shell-opaque-test
    ./brook-desktop-shell-opaque-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror source_size_policy_test.c -o brook-desktop-source-size-policy-test
    ./brook-desktop-source-size-policy-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_content_layer_test.c -o brook-desktop-content-layer-test
    ./brook-desktop-content-layer-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_client_cache_test.c -o brook-desktop-client-cache-test
    ./brook-desktop-client-cache-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_chrome_spans_test.c -o brook-desktop-chrome-spans-test
    ./brook-desktop-chrome-spans-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_glass_frame_test.c -o brook-desktop-glass-frame-test
    ./brook-desktop-glass-frame-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_surfaces_test.c -o brook-desktop-surfaces-test
    ./brook-desktop-surfaces-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_fence_recovery_test.c -o brook-desktop-fence-recovery-test
    ./brook-desktop-fence-recovery-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_blocked_recovery_test.c -o brook-desktop-blocked-recovery-test
    ./brook-desktop-blocked-recovery-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_blocked_hardware_test.c -o brook-desktop-blocked-hardware-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_independent_queue_test.c -o brook-desktop-independent-queue-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_shared_queue_test.c -o brook-desktop-shared-queue-test
    $CC -std=c11 -O2 -Wall -Wextra -Werror desktop_tile_test.c -o brook-desktop-tile-test
    ./brook-desktop-tile-test
  '';
  installPhase = ''
    mkdir -p $out/bin $out/lib $out/include
    cp brook-same-title-gpu-probe brook-pair-pixel-probe $out/bin/
    cp brook-vulkan-compositor-test brook-vulkan-external-compositor-test brook-vulkan-multi-compositor-test brook-vulkan-surface-test $out/bin/
    cp brook-vulkan-cross-process-test $out/bin/
    cp brook-vulkan-async-pair-test $out/bin/
    cp brook-desktop-chrome-bench $out/bin/
    cp brook-intel-cpu-try-test $out/bin/
    cp brook-vulkan-timeout-test $out/bin/
    cp brook-desktop-layers-test $out/bin/
    cp brook-desktop-source-commit-test $out/bin/
    cp brook-desktop-capture-timing $out/bin/
    cp brook-desktop-caret-test $out/bin/
    cp brook-desktop-supervisor brook-desktop-supervisor-serial $out/bin/
    cp brook-desktop-supervisor-test-late-fence $out/bin/
    cp brook-desktop-supervisor-test-blocked-fence $out/bin/
    cp brook-desktop-supervisor-test-chrome-spans $out/bin/
    cp brook-desktop-supervisor-test-gpu-source $out/bin/
    cp brook-desktop-supervisor-test-selective-capture $out/bin/
    cp brook-desktop-supervisor-test-selective-timing $out/bin/
    cp brook-desktop-backdrop-test $out/bin/
    cp brook-desktop-chrome-test $out/bin/
    cp brook-desktop-chrome-present-test $out/bin/
    cp brook-desktop-layers-vulkan-test $out/bin/
    cp brook-quad-pass-host-test brook-desktop-renderer-host-test brook-desktop-nv-body-test $out/bin/
    cp brook-desktop-renderer $out/bin/
    cp brook-rain-tune brook-snow-tune $out/bin/
    cp brook-desktop-supervisor-bare brook-desktop-supervisor-reuse-backdrop $out/bin/
    cp brook-desktop-renderer-test-source-crash $out/bin/
    cp brook-desktop-renderer-client-test $out/bin/
    cp brook-desktop-blocked-hardware-test $out/bin/
    cp brook-desktop-independent-queue-test $out/bin/
    cp brook-desktop-shared-queue-test $out/bin/
    cp brook-desktop-present-test $out/bin/
    cp brook-desktop-same-title-test $out/bin/
    cp brook-desktop-opacity-present-test $out/bin/
    cp brook-desktop-legacy-present-test $out/bin/
    cp brook-desktop-occlusion-present-test $out/bin/
    cp libbrook-vulkan-compositor.a $out/lib/
    cp renderer.h scene.h surface.h graphics_image.h graphics_layers.h graphics_pass.h quad_pass.h quad_plan.h $out/include/
  '';
}
