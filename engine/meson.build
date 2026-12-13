macgl_root = meson.get_external_property('macgl_root')

macgl_dispatch_c = custom_target(
  'macgl_dispatch.c',
  input : files('dispatch_table.txt'),
  output : 'macgl_dispatch.c',
  command : [prog_python, files('gen_dispatch.py'), '--table', '@INPUT@', '--c', '@OUTPUT@'],
)

macgl_extensions_h = custom_target(
  'macgl_extensions.h',
  input : [glapi_gen_gl_xml, files(meson.source_root() / 'src/mesa/main/extensions_table.h')],
  output : 'macgl_extensions.h',
  depend_files : files('apple_extensions.txt'),
  command : [prog_python, files('gen_extensions.py'),
             '--registry', '@INPUT0@', '--table', '@INPUT1@', '--out', '@OUTPUT@'],
)

libmacgl_gli = static_library(
  'macgl_gli',
  files('apple.c', 'context.c', 'drawable.c', 'library.c', 'log.c', 'parameters.c', 'pixelformat.c', 'surface.c'),
  macgl_dispatch_c,
  c_args : ['-DGL_SILENCE_DEPRECATION', '-Wall', '-Wno-unused-parameter', '-I' + macgl_root / 'kext'],
)

libmacgl_st = static_library(
  'macgl_st',
  files('st.c', 'macgl_virgl_winsys.c'), macgl_extensions_h,
  include_directories : [
    inc_include, inc_src, inc_mapi, inc_mesa, inc_gallium, inc_gallium_aux,
    inc_gallium_drivers, inc_gallium_winsys, inc_virtio,
  ],
  c_args : '-I' + macgl_root / 'kext',
  dependencies : [idep_mesautil, dep_libvirglcommon],
)

macgl_engine = shared_module(
  'GLEngine',
  link_whole : [libmacgl_gli, libmacgl_st],
  link_with : [libmesa_gallium, libgallium, libglsl, libglapi_static, libws_null],
  dependencies : [idep_nir, idep_mesautil, driver_swrast, driver_virgl, dep_libvirglcommon, dep_thread],
  link_args : ['-Wl,-exported_symbol,_gli*', '-framework', 'IOKit', '-framework', 'IOSurface', '-framework',
               'CoreFoundation'],
  name_prefix : '',
  name_suffix : 'bundle',
)

executable('macgl-dispatch-entries', 'dispatch_entries.c')
