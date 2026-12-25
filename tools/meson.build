upcie_libexecdir = get_option('libexecdir') / 'upcie'
upcie_extensiondir = get_option('datadir') / 'upcie' / 'extensions'

tools_conf = configuration_data()
tools_conf.set_quoted('UPCIE_VERSION', meson.project_version())
tools_conf.set_quoted('UPCIE_LIBEXECDIR', get_option('prefix') / upcie_libexecdir)
tools_conf.set_quoted('UPCIE_EXTENSIONDIR', get_option('prefix') / upcie_extensiondir)
tools_config_h = configure_file(configuration: tools_conf, output: 'upcie_tools_config.h')

# dmamem_va_to_iova() calls assert() on each lookup; -DNDEBUG removes the
# assert() so that 'upcie perf' times the lookup as it runs in a consumer built
# with NDEBUG
upcie_bin = executable(
  'upcie',
  ['upcie.c', 'upcie_env.c', 'upcie_perf.c', tools_config_h],
  include_directories: include_directories('../include'),
  c_args: ['-DNDEBUG'],
  install: true,
)

# The built-ins of tools/upcie.c, in the order of g_cli_builtins, which
# tools/tests/test_frontend.py compares with the output of 'upcie --list-cmds'
frontend_builtins = ['env', 'perf', 'test']

subdir('tests')
