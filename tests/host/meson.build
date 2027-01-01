# tests of source that also builds for the host, run without a GPU or Wine: the suite 'host', which CI runs whole
test('host_colorspace', executable('host_colorspace', 'colorspace.cpp',
                                 override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a display mode's frames paced on the screen's refreshes (mullion_pacing.hpp)
test('host_pacing', executable('host_pacing', 'pacing.cpp', override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# the built-in profile of an application reaches that application alone (config.cpp)
test('host_app_profiles', executable('host_app_profiles', ['app_profiles.cpp', '../../src/util/config/config.cpp',
                                    '../../src/util/util_string.cpp'],
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl='], override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# what the configuration logs has no folder of the user's in it (config.cpp, util_string.cpp)
test('host_config_log', executable('host_config_log', ['config_log.cpp', '../../src/util/config/config.cpp',
                                   '../../src/util/util_string.cpp'],
     include_directories : [mullion_native_include_path, include_directories('../../src/util', '../../src/winemetal')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl='], override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# nor has what the bridge, captures, profiles and dumps log
log_paths_parts = custom_target(input : ['log_paths_parts.py', '../../src/winemetal/unix/cache.c',
                                         '../../src/winemetal/unix/winemetal_unix.c',
                                         '../../src/mullion/mullion_capture.cpp', '../../src/mullion/mullion_diag.hpp',
                                         '../../src/d3d12/d3d12_pipeline_graphics.cpp',
                                         '../../src/d3d12/d3d12_command_queue.cpp'],
                                output : 'log_paths_parts.hpp',
                                command : [find_program('python3', native : true), '-I', '@INPUT@', '@OUTPUT@'])
test('host_log_paths', executable('host_log_paths', ['log_paths.cpp', log_paths_parts, '../../src/util/util_string.cpp'],
     include_directories : [mullion_native_include_path, include_directories('../../src/util', '../../src/winemetal')],
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_window_placement', executable('host_window_placement', 'window_placement.cpp',
                                         include_directories : include_directories('../../src/winemetal'),
                                         override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_display_cache', executable('host_display_cache', 'display_cache.cpp',
                                      include_directories : include_directories('../../src/winemetal'),
                                      override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_window_occlusion', executable('host_window_occlusion', 'window_occlusion.cpp',
                                         include_directories : include_directories('../../src/winemetal'),
                                         override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the watch of a view winemac.drv made, over its release and the next swap chain (winemetal_unix.c)
view_watch_parts = custom_target(input : ['view_watch_parts.py', '../../src/winemetal/unix/winemetal_unix.c'],
                                 output : 'view_watch_parts.hpp',
                                 depend_files : 'objc_parts.py',
                                 command : [find_program('python3', native : true), '-I', '@INPUT@', '@OUTPUT@'])
test('host_view_watch', executable('host_view_watch', ['view_watch.cpp', view_watch_parts],
     include_directories : include_directories('../../src/winemetal'),
     dependencies : dependency('threads', native : true), override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# a timed wait ends at its time and not at a wakeup before (thread.hpp's Windows branch), with Win32 faked
test('host_condition_variable', executable('host_condition_variable', 'condition_variable.cpp',
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     dependencies : dependency('threads', native : true), override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# a thread's closure goes with its last reference (thread.hpp's Windows branch), with Win32 faked
test('host_thread_lifetime', executable('host_thread_lifetime', 'thread_lifetime.cpp',
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     dependencies : dependency('threads', native : true), override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# no thread priority is a real-time one on macOS (thread.hpp's other branch), with its scheduler faked
test('host_thread_priority', executable('host_thread_priority', 'thread_priority.cpp',
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     dependencies : dependency('threads', native : true), override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# a frame on its way keeps its swap chain's semaphore (d3d12_latency.hpp), with Win32 faked
test('host_latency_semaphore', executable('host_latency_semaphore', 'latency_semaphore.cpp',
     include_directories : mullion_native_include_path, dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a present waits a bounded time for a drawable, and the last release frees the presenter (mullion_presenter.hpp), with
# the bridge faked as far as a present calls it: what else the source needs goes with its unused functions
test('host_presenter', executable('host_presenter', 'presenter.cpp',
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows; vptr checks would name types of the functions that go
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers', '-fno-sanitize=vptr'],
     link_args : ['-Wl,-dead_strip'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# parts of Direct3D 12's queue, device, pipelines, textures and command lists, which only a Windows compiler takes whole
d3d12_parts = custom_target(input : ['d3d12_parts.py', '../../src/d3d12/d3d12_command_queue.cpp',
                                     '../../src/d3d12/d3d12_device.hpp', '../../src/d3d12/d3d12_device.cpp',
                                     '../../src/d3d12/d3d12_pipeline_graphics.cpp',
                                     '../../src/d3d12/d3d12_texture.cpp', '../../src/d3d12/d3d12_command_list.cpp'],
                            output : 'd3d12_parts.hpp',
                            command : [find_program('python3', native : true), '-I', '@INPUT@', '@OUTPUT@'])
test('host_queue_ends', executable('host_queue_ends', ['queue_ends.cpp', d3d12_parts],
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     cpp_args : ['-Wno-missing-field-initializers'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# which pipelines the archive says it kept, and which files a failed write leaves (d3d12_device.cpp)
test('host_pipeline_archive', executable('host_pipeline_archive', ['pipeline_archive.cpp', '../../src/util/util_string.cpp',
                                                              d3d12_parts],
     include_directories : [mullion_native_include_path, include_directories('../../src/winemetal', '../../src/util')],
     cpp_args : ['-Wno-missing-field-initializers'], link_args : ['-Wl,-dead_strip'],
     dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a pipeline is whole before its compile is queued (d3d12_pipeline_graphics.cpp)
test('host_pipeline_compile', executable('host_pipeline_compile', ['pipeline_compile.cpp', d3d12_parts],
     include_directories : [mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-Wno-missing-field-initializers'], link_args : ['-Wl,-dead_strip'],
     dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# threads that make a texture's first cast view and those that record with it (d3d12_texture.cpp,
# d3d12_command_list.cpp)
test('host_cast_twin', executable('host_cast_twin',
     ['cast_twin.cpp', '../../src/mullion/mullion_format.cpp', '../../src/mullion/mullion_allocation.cpp',
      '../../src/mullion/mullion_residency.cpp', d3d12_parts],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows; vptr checks would name types of the functions that go
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers', '-fno-sanitize=vptr'],
     link_args : ['-Wl,-dead_strip'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the zeros a new committed depth or stencil texture gets, with Metal faked (d3d12_texture.cpp)
test('host_zero_depth_stencil', executable('host_zero_depth_stencil',
     ['zero_depth_stencil.cpp', '../../src/mullion/mullion_format.cpp', d3d12_parts],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-Wno-missing-field-initializers'], link_args : ['-Wl,-dead_strip'],
     dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a pipeline list as it is read, and what is known of its pipelines from launch to launch (d3d12_pipeline_list.hpp)
test('host_pipeline_list', executable('host_pipeline_list', ['pipeline_list.cpp', '../../src/d3d12/d3d12_pipeline_list.cpp',
                                      '../../src/util/util_string.cpp', '../../src/util/sha1/sha1_util.cpp',
                                      '../../src/util/sha1/sha1.c'],
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     cpp_args : ['-Wno-missing-field-initializers'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# a sample mask that masks nothing (d3d12_sample_mask.hpp)
test('host_sample_mask', executable('host_sample_mask', 'sample_mask.cpp',
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# what a Metal 4 command buffer leaves for the next (winemetal_unix.c), whose Objective-C only Apple's compiler takes
metal4_parts = custom_target(input : ['metal4_parts.py', '../../src/winemetal/unix/winemetal_unix.c'],
                             output : 'metal4_parts.hpp',
                             depend_files : 'objc_parts.py',
                             command : [find_program('python3', native : true), '-I', '@INPUT@', '@OUTPUT@'])
test('host_metal4_buffers', executable('host_metal4_buffers', ['metal4_buffers.cpp', metal4_parts],
     include_directories : include_directories('../../src/winemetal'),
     # of what is left out of its functions
     cpp_args : ['-Wno-missing-field-initializers', '-Wno-unused-variable', '-Wno-unused-but-set-variable'],
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# Metal 4 residency pointer sets and per-encoder blit/AS hazard tracker (mullion_metal4_state.h)
test('host_metal4_state', executable('host_metal4_state', 'metal4_state_test.cpp',
     include_directories : include_directories('../../src/winemetal'),
     dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# Direct3D 12's passes share no name with mullion_context.hpp's (d3d12_command_encoder.hpp)
test('host_pass_types', executable('host_pass_types', 'pass_types.cpp',
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows; vptr checks would name types of the functions that go
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers', '-fno-sanitize=vptr'],
     link_args : ['-Wl,-dead_strip'], override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# which waits for a fence are warned of, and when (d3d12_outstanding_waits.hpp)
test('host_outstanding_waits', executable('host_outstanding_waits', 'outstanding_waits.cpp',
     dependencies : dependency('threads', native : true), override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# when MetalFX has something to upscale (mullion_upscale.hpp)
test('host_upscale', executable('host_upscale', 'upscale.cpp', override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# how long a hidden window's Present waits (mullion_window.hpp), with the window and the bridge faked
test('host_window_throttle', executable('host_window_throttle', 'window_throttle.cpp',
                                        include_directories : [mullion_native_include_path,
                                                               include_directories('../../src/winemetal')],
                                        cpp_args : ['-Wno-missing-field-initializers'],
                                        override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the frames Wine's hitch profiler gets (mullion_heat_prof.h), from a profiler this executable exports
test('host_heat_prof', executable('host_heat_prof', 'heat_prof.cpp', export_dynamic : true,
                                  include_directories : include_directories('../../src/winemetal'),
                                  dependencies : [dependency('threads', native : true), dependency('dl', native : true)],
                                  override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a write to the shader store borrows its key and value only until it ends (mullion_cache_write.h)
test('host_cache_write', executable('host_cache_write', 'cache_write.c',
                                    include_directories : include_directories('../../src/winemetal'),
                                    link_args : ['-arch', native_compiler_arch, '-lsqlite3'], native : true),
     suite : 'host')
test('host_geometry_budget', executable('host_geometry_budget', 'geometry_budget.cpp',
                                      include_directories : mullion_native_include_path,
                                      # log.hpp's, which only a Windows compiler knows
                                      cpp_args : ['-D__cdecl='],
                                      override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_viewport_enlargement',
     executable('host_viewport_enlargement', 'viewport_enlargement.cpp',
                include_directories : [mullion_include_path, mullion_native_include_path,
                                       include_directories('../../src/winemetal', '../../src/util')],
                cpp_args : ['-Wno-missing-field-initializers'],
                override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_format', executable('host_format', ['format.cpp', '../../src/util/util_string.cpp'],
                             include_directories : mullion_native_include_path,
                             override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the memory budget never rises with macOS's memory pressure (mullion_budget.hpp)
test('host_budget', executable('host_budget', 'budget.cpp', override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# an allocation outlives its place in the device's residency set (mullion_residency.hpp), with the bridge faked
test('host_residency', executable('host_residency', ['residency.cpp', '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_native_include_path, include_directories('../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-Wno-missing-field-initializers'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# parts of Direct3D 11's context, which only a Windows compiler takes whole
d3d11_parts = custom_target(input : ['d3d11_parts.py', '../../src/d3d11/d3d11_context_impl.cpp'],
                            output : 'd3d11_parts.hpp',
                            command : [find_program('python3', native : true), '-I', '@INPUT0@', '@INPUT1@', '@OUTPUT@'])
# which copies go before the open render pass (d3d11_context_impl.cpp)
test('host_hoisted_copies', executable('host_hoisted_copies', ['hoisted_copies.cpp', d3d11_parts],
                                       override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a texture's first contents reach Metal also where an upload runs out of room (mullion_resource_initializer.hpp), with
# the bridge faked as far as these call it: what else the sources need goes with their unused functions
test('host_resource_initializer', executable('host_resource_initializer',
     ['resource_initializer.cpp', '../../src/mullion/mullion_format.cpp', '../../src/mullion/mullion_allocation.cpp',
      '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows; vptr checks would name types of the functions that go
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers', '-fno-sanitize=vptr'],
     link_args : ['-Wl,-dead_strip'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the last reference to an allocation sees what other threads wrote before they dropped theirs (mullion_allocation.hpp)
test('host_allocation_refs', executable('host_allocation_refs',
     ['allocation_refs.cpp', '../../src/mullion/mullion_allocation.cpp'],
     include_directories : include_directories('../../src/util'), dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a block Metal refused a staging ring leaves room for nothing (mullion_ring_bump_allocator.hpp), with the bridge faked
test('host_staging_ring', executable('host_staging_ring', ['staging_ring.cpp', '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-Wno-missing-field-initializers'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# D3D11's Metal 4 queue and the presents it hands to Metal 3 (mullion_metal4.hpp), with the bridge faked
test('host_metal4', executable('host_metal4',
     ['metal4.cpp', '../../src/mullion/mullion_metal4.cpp', '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-Wno-missing-field-initializers'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# which depth-stencil planes a D3D11 render pass attaches (mullion_pass_planes.hpp)
test('host_pass_planes', executable('host_pass_planes', 'pass_planes.cpp', override_options : ['cpp_std=c++20'],
                                    native : true), suite : 'host')
# which clears a render pass takes and what they wait for (ArgumentEncodingContext::checkEncoderRelation), with the bridge
# faked as far as the context's constructor calls it: what else mullion_context.cpp needs goes with its unused functions
test('host_encoder_relation', executable('host_encoder_relation',
     ['encoder_relation.cpp', '../../src/mullion/mullion_deptrack.cpp', '../../src/mullion/mullion_allocation.cpp',
      '../../src/mullion/mullion_format.cpp'],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows; vptr checks would name types of the functions that go
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers', '-fno-sanitize=vptr'],
     link_args : ['-Wl,-dead_strip'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a slot's hazard mark follows the view bound to it (mullion_binding_set.hpp)
test('host_binding_set', executable('host_binding_set', 'binding_set.cpp',
                                    include_directories : include_directories('../../src/util'),
                                    override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_rc_self_move', executable('host_rc_self_move', 'rc.cpp',
                                    override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_metal_reference', executable('host_metal_reference', 'metal_reference.cpp',
                                       cpp_args : ['-Wno-missing-field-initializers'],
                                       override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_packed_variant_list', executable('host_packed_variant_list', 'packed_variant_list.cpp',
                                           override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_private_data', executable('host_private_data', ['private_data.cpp', '../../src/util/com/com_private_data.cpp'],
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_denorm', executable('host_denorm', 'denorm.cpp', include_directories : include_directories('metal'),
                             override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_tessellator',
     executable('host_tessellator', ['tessellator.cpp', '../reference/reference.cpp'],
                include_directories : include_directories('metal', '../../src/airconv', '../../src/airconv/shaders', '../../libs'),
                # the reference's and the Metal source's, neither written for this compiler's warnings
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     # every factor and partitioning on one core: about 270 s on CI's runner, past 300 s when the runner is loaded
     suite : 'host', timeout : 900)
# the device's tessellation templates, made as the device makes them
test('host_tessellation_templates',
     executable('host_tessellation_templates',
                ['tessellation_templates.cpp', '../reference/reference.cpp',
                 '../../src/mullion/mullion_tessellation_templates.cpp'],
                include_directories : include_directories('metal', '../../src/airconv', '../../src/airconv/shaders',
                                                          '../../libs', '../../src/mullion'),
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 600)
# the converter's own functions, built for the host as the bridge links them, in one library the tests share: macOS
# scans a new executable for malware at its first launch, about 15 s for each that carried its own copy of LLVM
airconv_host_lib = shared_library('airconv_host', link_whole : [airconv_lib_darwin, dxbc_parser_native_lib],
                                  link_args : [llvm_ld_flags_darwin, llvm_deps], native : true)
airconv_host_dep = declare_dependency(link_with : airconv_host_lib,
                                      include_directories : [mullion_include_path, mullion_native_include_path,
                                                             include_directories('../../src/airconv')])
test('host_readerio_frame', executable('host_readerio_frame', 'readerio_frame.cpp',
     include_directories : llvm_include_path_darwin, dependencies : airconv_host_dep,
     native : true), suite : 'host')
test('host_ray_dispatchers',
     executable('host_ray_dispatchers', 'ray_dispatchers.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_parse_shared',
     executable('host_parse_shared', 'parse_shared.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_coherent_version',
     executable('host_coherent_version', 'coherent_version.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_pixel_input_declarations',
     executable('host_pixel_input_declarations', 'pixel_input_declarations.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_geometry_payload',
     executable('host_geometry_payload', 'geometry_payload.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_geometry_packing',
     executable('host_geometry_packing', 'geometry_packing.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_dxil_header',
     executable('host_dxil_header', 'dxil_header.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_position_invariance',
     executable('host_position_invariance', 'position_invariance.cpp',
                include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
test('host_metallib_header',
     executable('host_metallib_header', 'metallib_header.cpp', include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
# which DXIL operations shaders use, for tests/coverage.py; it reads DXIL with the LLVM the converter is built with
executable('dxilops', ['dxilops.cpp'], include_directories : llvm_include_path_darwin,
           link_args : [ llvm_ld_flags_darwin, llvm_deps ], cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true)
# the tests' own container hash against the hashes real shaders carry; it wants directories of them (MULLION_HASHED)
test('host_dxbc_hash', executable('host_dxbc_hash', ['dxbchash.cpp'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# the bridge's shader store, which is Objective-C built as the bridge builds it
test('host_shader_store',
     executable('host_shader_store', ['shader_store.c', '../../src/winemetal/unix/cache.c'],
                include_directories : [mullion_include_path, include_directories('../../src/winemetal', '../../src/airconv')],
                c_args : ['-ObjC', '-w'],
                # the native architecture reaches only C++ links (the project's link arguments)
                link_args : ['-arch', native_compiler_arch, '-framework', 'Foundation', '-framework', 'Metal',
                             '-lsqlite3'],
                native : true),
     suite : 'host', timeout : 120)
# converted texture reads and atomics through Apple's verifier, which xcrun finds beside Metal's compiler
test('host_texel_forms',
     executable('host_texel_forms', 'texel_forms.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 300)
test('host_air_opt',
     executable('host_air_opt', 'air_opt.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 300)
# through Apple's verifier like host_texel_forms, whose time a busy runner stretches as much (15 s to 117 s under the
# sanitizers on CI)
test('host_programmable_offsets',
     executable('host_programmable_offsets', 'programmable_offsets.cpp', dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     args : files('../corpus/ps.1156335f9c0abca6.dxbc', '../corpus/ps.4cfe475e8f592b70.dxbc',
                  '../corpus/ps.5c2170707ec98f34.dxbc', '../corpus/ps.fd9f41d20fd99d26.dxbc'),
     suite : 'host', timeout : 300)
# SHA-1's digests; where the native compiler targets Arm, its blocks go through the ARMv8 SHA-1 instructions as an Arm build's do
test('host_sha1', executable('host_sha1', 'sha1.cpp', '../../src/util/sha1/sha1.c',
                           include_directories : include_directories('../../src/util'), override_options : ['cpp_std=c++20'],
                           native : true), suite : 'host')
test('host_diag_profile', find_program('python3', native : true), args : files('diag.py'), suite : 'host')
test('host_diag_statistics', find_program('python3', native : true), args : files('diag_statistics.py'), suite : 'host')
# a profile's snapshots of the GPU driver's statistics, read once a second on a thread of its own (mullion_diag.hpp),
# with the bridge faked
test('host_diag_background', executable('host_diag_background', ['diag_background.cpp',
                                             '../../src/util/util_string.cpp'],
     include_directories : [mullion_native_include_path, include_directories('../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-Wno-missing-field-initializers'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_mutate', find_program('python3', native : true), args : files('mutate.py'), suite : 'host')
test('host_install', find_program('python3', native : true),
     args : files('install.py') + [meson.project_source_root() / 'install.sh'], suite : 'host')
test('host_compiler_install', find_program('python3', native : true),
     args : files('compiler_install.py') + [meson.project_source_root() / 'tests/run.py'], suite : 'host')
test('host_lock', find_program('python3', native : true),
     args : files('lock.py') + [meson.project_source_root() / 'tests/run.py'], suite : 'host')
test('host_kept', find_program('python3', native : true),
     args : files('kept.py') + [meson.project_source_root() / 'tests/run.py'], suite : 'host')
test('host_admission', find_program('python3', native : true),
     args : files('admission.py') + [meson.project_source_root() / 'tests/run.py'], suite : 'host')
test('host_frames', find_program('python3', native : true),
     args : files('frames.py') + [meson.project_source_root() / 'tools/frames.py'], suite : 'host')
test('host_metal_target', find_program('python3', native : true), args : [files('metal_target.py'), d3d11_dll, macos_min],
     suite : 'host')
# the option names in src/ and in mullion.conf held against each other in both directions, over this tree and over
# fixtures that must fail -- a guard nobody showed failing is a guard nobody can trust
test('host_config_keys', find_program('python3', native : true),
     args : files('config_keys.py') + [meson.project_source_root()], suite : 'host')
# every field of the shader compilation arguments a 32-bit program's are rebuilt into, assigned from them
test('host_thunk32_args', find_program('python3', native : true),
     args : files('thunk32_args.py') + [meson.project_source_root()], suite : 'host')
# the router's rules, every one of them, without a GPU or a Windows: the policy takes its input as an argument, so
# precedence, the environment and the 32-bit rule are all reachable here
test('host_router', executable('host_router', 'router.cpp', override_options : ['cpp_std=c++20'], native : true), suite : 'host')
