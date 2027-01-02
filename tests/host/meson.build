# tests of source that also builds for the host, run without a GPU or Wine: the suite 'host', which CI runs whole
test('host_colorspace', executable('host_colorspace', 'colorspace.cpp',
                                 override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a display mode's frames paced on the screen's refreshes (mullion_pacing.hpp)
test('host_pacing', executable('host_pacing', 'pacing.cpp', override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
test('host_window_placement', executable('host_window_placement', 'window_placement.cpp',
                                         include_directories : include_directories('../../src/winemetal'),
                                         override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_display_cache', executable('host_display_cache', 'display_cache.cpp',
                                      include_directories : include_directories('../../src/winemetal'),
                                      override_options : ['cpp_std=c++20'], native : true), suite : 'host')
test('host_window_occlusion', executable('host_window_occlusion', 'window_occlusion.cpp',
                                         include_directories : include_directories('../../src/winemetal'),
                                         override_options : ['cpp_std=c++20'], native : true), suite : 'host')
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
# a freed buffer serves the next allocation without leaving the set (mullion_buffer_pool.hpp), with the bridge faked
test('host_buffer_pool', executable('host_buffer_pool',
     ['buffer_pool.cpp', '../../src/mullion/mullion_allocation.cpp', '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers'],
     dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the lock ID3D11Multithread protects a device with (d3d11_multithread.hpp)
test('host_device_mutex', executable('host_device_mutex', 'device_mutex.cpp',
     include_directories : [mullion_native_include_path, include_directories('../../src/util')],
     cpp_args : ['-Wno-missing-field-initializers'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the database of D3D11 pipeline recipes (unix/mullion_recipes.h)
test('host_recipe_store', executable('host_recipe_store', 'recipe_store.c', link_args : ['-lsqlite3'], native : true),
     suite : 'host')
test('host_sha256', executable('host_sha256', 'sha256.cpp', override_options : ['cpp_std=c++20'], native : true),
     suite : 'host')
# a released texture serves the next of its description without leaving the set (D3D11TexturePool), with the bridge faked
test('host_texture_pool', executable('host_texture_pool',
     ['texture_pool.cpp', '../../src/mullion/mullion_allocation.cpp', '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers'],
     dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# parts of Direct3D 11's sources, which only a Windows compiler takes whole
d3d11_parts = custom_target(input : ['d3d11_parts.py', '../../src/d3d11/d3d11_context_impl.cpp',
                                     '../../src/d3d11/d3d11_pipeline.cpp', '../../src/d3d11/d3d11_shader.cpp',
                                     '../../src/d3d11/d3d11_state_object.cpp',
                                     '../../src/d3d11/d3d11_texture_device.cpp'],
                            output : 'd3d11_parts.hpp',
                            command : [find_program('python3', native : true), '-I', '@INPUT0@',
                                       meson.current_source_dir() / '../../src/d3d11', '@OUTPUT@'])
# draws sample what D3D11's order gives them, though uploads go before the pass (SnapshotUpdate), with the bridge faked
test('host_texture_snapshots', executable('host_texture_snapshots',
     ['texture_snapshots.cpp', d3d11_parts, '../../src/mullion/mullion_allocation.cpp',
      '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers'],
     dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host', timeout : 120)
# a compute shader that was not converted gives no pipeline (d3d11_pipeline.cpp), with the bridge faked
test('host_compute_pipeline', executable('host_compute_pipeline', ['compute_pipeline.cpp', d3d11_parts],
     include_directories : [mullion_native_include_path, include_directories('../../src/winemetal', '../../src/util')],
     cpp_args : ['-Wno-missing-field-initializers'],
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a D3D11 pipeline's recipe gives the pipeline again, in another process and build (d3d11_pipeline_replay.hpp), with the
# device faked and the bridge's store the real one
test('host_pipeline_replay', executable('host_pipeline_replay',
     ['pipeline_replay.cpp', d3d11_parts, '../../src/util/util_sha256.cpp', '../../src/util/sha1/sha1.c',
      '../../src/util/sha1/sha1_util.cpp'],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/d3d11', '../../src/mullion', '../../src/winemetal',
                                                '../../src/util', '../../src/airconv', '../../src/dxgi', '../../libs')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers'],
     link_args : ['-lsqlite3'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# mullion-prewarm.exe's command line, its input, its output and how it ends (tools/prewarm), with the device faked
test('host_prewarm', executable('host_prewarm', 'prewarm.cpp',
     include_directories : [mullion_native_include_path,
                            include_directories('../../src/d3d11', '../../src/util', '../../tools/prewarm')],
     cpp_args : ['-Wno-missing-field-initializers'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# a texture's first contents reach Metal also where an upload runs out of room (mullion_resource_initializer.hpp), with
# the bridge faked as far as these call it: what else the sources need goes with their unused functions
test('host_resource_initializer', executable('host_resource_initializer',
     ['resource_initializer.cpp', '../../src/mullion/mullion_format.cpp', '../../src/mullion/mullion_allocation.cpp',
      '../../src/mullion/mullion_metal4.cpp', '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows; vptr checks would name types of the functions that go
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers', '-fno-sanitize=vptr'],
     link_args : ['-Wl,-dead_strip'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# D3D11's Metal 4 queue, the presents it hands to Metal 3 (mullion_metal4.hpp) and its spatial scaler, with the
# bridge faked
test('host_metal4', executable('host_metal4',
     ['metal4.cpp', '../../src/mullion/mullion_metal4.cpp', '../../src/mullion/mullion_residency.cpp',
      '../../src/mullion/mullion_scaler.cpp'],
     include_directories : [mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows; vptr checks would name types of the functions that go
     cpp_args : ['-D__cdecl=', '-Wno-missing-field-initializers', '-fno-sanitize=vptr'],
     # the other scalers', which read the configuration
     link_args : ['-Wl,-dead_strip'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# the pool D3D11 compiles pipelines on (mullion_tasks.hpp)
test('host_tasks', executable('host_tasks', 'tasks.cpp',
     include_directories : [mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows
     cpp_args : ['-D__cdecl=', '-Wno-missing-field-initializers'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# which depth-stencil planes a D3D11 render pass attaches (mullion_pass_planes.hpp)
test('host_pass_planes', executable('host_pass_planes', 'pass_planes.cpp', override_options : ['cpp_std=c++20'],
                                    native : true), suite : 'host')
# what a D3D11 draw binds of the raster scale, the depth ranges and the vertex buffers (d3d11_context_impl.cpp's
# PassBindings)
pass_bindings = custom_target(input : ['pass_bindings.py', '../../src/d3d11/d3d11_context_impl.cpp'],
                              output : 'pass_bindings.hpp',
                              command : [find_program('python3', native : true), '-I', '@INPUT@', '@OUTPUT@'])
test('host_pass_bindings', executable('host_pass_bindings', ['pass_bindings.cpp', pass_bindings],
                                      include_directories : include_directories('../../src/util'),
                                      override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# which draw d3d11.metalSpatialUpscale takes for the stretch of a game's 3D scene, and the upscalers kept for it
# (d3d11_subsample.hpp)
test('host_subsample', executable('host_subsample', 'subsample.cpp', override_options : ['cpp_std=c++20'],
                                  native : true), suite : 'host')
# which emulations a D3D11 shader leaves out with the samplers bound to it (d3d11_sampler_emulation.hpp)
test('host_sampler_emulation', executable('host_sampler_emulation', 'sampler_emulation.cpp',
                                          include_directories : include_directories('../../src/airconv',
                                                                                    '../../src/winemetal'),
                                          override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# which clears a render pass takes and what they wait for (ArgumentEncodingContext::checkEncoderRelation), and the order of
# an encoder's commands (flushCommands), with the bridge faked as far as these call it: what else mullion_context.cpp
# needs goes with its unused functions
test('host_encoder_relation', executable('host_encoder_relation',
     ['encoder_relation.cpp', '../../src/mullion/mullion_deptrack.cpp', '../../src/mullion/mullion_allocation.cpp',
      '../../src/mullion/mullion_format.cpp', '../../src/mullion/mullion_metal4.cpp',
      '../../src/mullion/mullion_residency.cpp'],
     include_directories : [mullion_include_path, mullion_native_include_path,
                            include_directories('../../src/mullion', '../../src/winemetal', '../../src/util')],
     # log.hpp's, which only a Windows compiler knows; vptr checks would name types of the functions that go
     cpp_args : ['-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-Wno-missing-field-initializers', '-fno-sanitize=vptr'],
     link_args : ['-Wl,-dead_strip'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host')
# what Direct3D 11's contexts bind to draws, whole: the real device on a software Metal (software_metal/)
test('host_d3d11_bindings', executable('host_d3d11_bindings',
     ['d3d11_bindings.cpp', 'software_metal/mullion.cpp', 'software_metal/d3d11.cpp', 'software_metal/util.cpp',
      '../../src/d3d11/d3d11_context_imm.cpp', '../../src/d3d11/d3d11_context_def.cpp', 'software_metal/unused.c',
      '../../src/util/sha1/sha1.c'],
     include_directories : [mullion_include_path, mullion_native_include_path, include_directories('software_metal',
                            'metal', '../../src', '../../src/mullion', '../../src/winemetal', '../../src/util',
                            '../../src/airconv', '../../src/airconv/shaders', '../../src/dxgi', '../../src/d3d11')],
     # -O0 and -w: 20,000 lines that another compiler builds and warns of. a resource is called through interfaces it
     # has the functions of and doesn't derive from, which vptr checks refuse
     cpp_args : ['-O0', '-w', '-D__cdecl=', '-DMULLION_PAGE_SIZE=4096', '-fno-sanitize=vptr',
                 '-include', 'windows_rest.hpp'],
     link_args : ['-Wl,-dead_strip'], dependencies : dependency('threads', native : true),
     override_options : ['cpp_std=c++20'], native : true), suite : 'host', timeout : 300)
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
test('host_implicit_samplers',
     executable('host_implicit_samplers', 'implicit_samplers.cpp', dependencies : airconv_host_dep,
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
# a vertex shader pulls its attributes without a branch and reads only what is bound (pull_vec4_from_addr)
test('host_vertex_pulling',
     executable('host_vertex_pulling', 'vertex_pulling.cpp', include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
# a constant buffer row a shader names is loaded in full and kept only where it is bound (LoadConstantBuffer)
test('host_constant_rows',
     executable('host_constant_rows', 'constant_rows.cpp', include_directories : llvm_include_path_darwin,
                dependencies : airconv_host_dep,
                cpp_args : ['-w'], override_options : ['cpp_std=c++20'], native : true),
     suite : 'host', timeout : 120)
# a guard that changes no value of a sign leaves nothing behind, and one that does stays (FoldSignGuardsPass)
test('host_sign_guards',
     executable('host_sign_guards', 'sign_guards.cpp', include_directories : llvm_include_path_darwin,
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
test('host_diag_hitches', find_program('python3', native : true), args : files('diag_hitches.py'), suite : 'host')
# a profile's snapshots and hitches, written once a second by a thread of its own (mullion_diag.hpp), with the bridge
# faked
test('host_diag_background', executable('host_diag_background', 'diag_background.cpp',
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
