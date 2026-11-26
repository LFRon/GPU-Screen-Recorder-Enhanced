# Neither ffmpeg nor most of the libraries it depends on use meson, so they are built with their own build systems
# when meson is configured and the libav* dependencies are overridden with the result.

ffmpeg_decoding = get_option('ffmpeg_decoding')
ffmpeg_linking = ffmpeg_shared ? 'shared' : 'static'
ffmpeg_libs = ['libavformat', 'libavfilter', 'libavcodec', 'libswresample', 'libavutil']
ffmpeg_install_dir = get_option('prefix') / get_option('libdir') / 'gpu-screen-recorder' / 'ffmpeg'
ffmpeg_output_dir = meson.current_build_dir() / 'install'
deps_prefix = meson.current_build_dir() / 'deps'

build_script = find_program('build.sh')
build_env = environment({'CC' : ' '.join(cc.cmd_array())})
if add_languages('cpp', native : false, required : ffmpeg_decoding)
    build_env.set('CXX', ' '.join(meson.get_compiler('cpp').cmd_array()))
endif

# srt links against mbedtls and ffmpeg links against all of them, so the order matters.
libraries = ['nv-codec-headers', 'x264', 'opus', 'lame', 'mbedtls', 'srt']
if ffmpeg_decoding
    libraries += ['dav1d', 'x265', 'svt-av1', 'libvpx']
endif
libraries += ['ffmpeg']

library_args = {
    'ffmpeg' : [ffmpeg_output_dir, ffmpeg_install_dir, ffmpeg_linking, ffmpeg_decoding.to_string()],
}

foreach library : libraries
    build_result = run_command(build_script, library, subproject(library).get_variable('source_dir'), meson.current_build_dir() / library,
        deps_prefix, library_args.get(library, []), env : build_env, check : true)
    if build_result.stderr().strip() != ''
        message(build_result.stderr().strip())
    endif
endforeach

pkgconfig = find_program('pkg-config')
pkgconfig_env = environment()

if ffmpeg_shared
    ffmpeg_staged_dir = ffmpeg_output_dir + ffmpeg_install_dir
    ffmpeg_build_rpath = ffmpeg_staged_dir / 'lib'
    pkgconfig_env.set('PKG_CONFIG_PATH', ffmpeg_staged_dir / 'lib' / 'pkgconfig')
    pkgconfig_env.set('PKG_CONFIG_SYSROOT_DIR', ffmpeg_output_dir)
    pkgconfig_libs_args = ['--libs']

    install_subdir(ffmpeg_staged_dir / 'lib', install_dir : ffmpeg_install_dir, follow_symlinks : false)
    install_subdir(ffmpeg_staged_dir / 'include', install_dir : ffmpeg_install_dir)
else
    pkgconfig_env.set('PKG_CONFIG_PATH', ffmpeg_output_dir / 'lib' / 'pkgconfig')
    pkgconfig_libs_args = ['--static', '--libs']
endif

ffmpeg_cflags = run_command(pkgconfig, '--cflags', ffmpeg_libs, env : pkgconfig_env, check : true).stdout().split()
ffmpeg_ldflags = run_command(pkgconfig, pkgconfig_libs_args, ffmpeg_libs, env : pkgconfig_env, check : true).stdout().split()

ffmpeg_dep = declare_dependency(compile_args : ffmpeg_cflags, link_args : ffmpeg_ldflags)

foreach ffmpeg_lib : ffmpeg_libs
    meson.override_dependency(ffmpeg_lib, ffmpeg_dep)
endforeach
