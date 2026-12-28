prewarm_exe = executable('mullion-prewarm', 'mullion_prewarm.cpp',
  include_directories : [ mullion_include_path, include_directories('../../src/d3d11', '../../src/util') ],
  link_with           : d3d11_dll,
  link_args           : ['-municode'],
  install             : true,
  install_dir         : windows_native_install_dir,
)

if wine_builtin_dll
custom_target('postprocess_mullion_prewarm',
  input : prewarm_exe,
  output: 'mullion-prewarm.exe.postproc',
  command : [ winebuild, '--builtin', '@INPUT@' ],
  depends : prewarm_exe,
  build_by_default : true
)
endif
