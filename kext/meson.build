project('macgl-kext', 'c', 'cpp', meson_version : '>=1.1',
        default_options : ['optimization=2', 'debug=false', 'warning_level=1'])

sdk = meson.get_external_property('macgl_sdk')
version = get_option('version')

add_project_arguments('-Wno-unused-parameter', language : ['c', 'cpp'])

executable('MacVirtIOGPUGA', 'ga/MacVirtIOGPUGA.c',
  c_args : '-fvisibility=hidden',
  link_args : ['-bundle', '-framework', 'CoreFoundation', '-framework', 'IOKit'],
)

if host_machine.cpu_family() != 'x86_64'
  subdir_done()
endif

foreach name, plist : {'MacVirtIOGPU' : 'Info.plist', 'MacVirtIOGPUGA' : 'ga/Info.plist',
                      'MacVirtIOGPUIOSurface' : 'iosurface/Info.plist'}
  configure_file(input : plist, output : name + '.plist', configuration : {'VERSION' : version})
endforeach

kernel_args = [
  '-mkernel', '-nostdinc', '-isystem', sdk / 'System/Library/Frameworks/Kernel.framework/Headers',
  '-I' + meson.get_external_property('macgl_root') / 'mesa/src/src/virtio/virtio-gpu',
  '-DKERNEL', '-DKERNEL_PRIVATE', '-DDRIVER_PRIVATE', '-DAPPLE', '-DNeXT',
]

# _start and _stop come from libkmod.a. Its members are linked directly, because the old archive lacks the alignment
# ld64 wants.
kmod = custom_target('kmod',
  input : sdk / 'usr/lib/libkmod.a',
  output : ['c_start.o', 'c_stop.o'],
  command : ['sh', '-c',
             'cd "$1" && xcrun lipo -thin x86_64 "$2" -output libkmod.a && xcrun ar x libkmod.a c_start.o c_stop.o',
             'sh', '@OUTDIR@', '@INPUT@'],
)

kext_cpp_args = kernel_args + ['-fapple-kext', '-std=gnu++11', '-fno-exceptions', '-fno-rtti',
                               '-Wno-inconsistent-missing-override']
# 10.6 and 10.7 refuse a kext with a load command they do not know, such as the LC_SOURCE_VERSION ld adds.
kext_link_args = ['-nostdlib', '-Xlinker', '-kext', '-Xlinker', '-no_source_version', '-lcc_kext']

executable('MacVirtIOGPU',
  files('MacVirtIOGPU.cpp', 'MacVirtIOGPUAccelerator.cpp', 'MacVirtIOGPUClient.cpp',
        'MacVirtIOGPUGAClient.cpp', 'MacVirtIOGPUSurface.cpp', 'VirtIOGPU.cpp', 'VirtIOPCI.cpp',
        'kmod_info.c'),
  kmod,
  c_args : kernel_args + ['-DKEXT_ID=org.macgl.MacVirtIOGPU', '-DKEXT_VERSION="' + version + '"'],
  cpp_args : kext_cpp_args,
  link_args : kext_link_args,
)

# Its own kext: it links IOSurface.kext, whose compatible version the installer writes into its Info.plist.
executable('MacVirtIOGPUIOSurface',
  files('iosurface/MacVirtIOGPUIOSurface.cpp', 'kmod_info.c'),
  kmod,
  c_args : kernel_args + ['-DKEXT_ID=org.macgl.MacVirtIOGPUIOSurface', '-DKEXT_VERSION="' + version + '"'],
  cpp_args : kext_cpp_args,
  link_args : kext_link_args,
)

executable('macgl-display', 'agent/macgl-display.c',
  link_args : ['-framework', 'Carbon', '-framework', 'IOKit'],
)
