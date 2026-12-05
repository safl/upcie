upcie_libexecdir = get_option('libexecdir') / 'upcie'
upcie_extensiondir = get_option('datadir') / 'upcie' / 'extensions'

tools_conf = configuration_data()
tools_conf.set_quoted('UPCIE_VERSION', meson.project_version())
tools_conf.set_quoted('UPCIE_LIBEXECDIR', get_option('prefix') / upcie_libexecdir)
tools_conf.set_quoted('UPCIE_EXTENSIONDIR', get_option('prefix') / upcie_extensiondir)
tools_config_h = configure_file(configuration: tools_conf, output: 'upcie_tools_config.h')

# dmamem_va_to_iova() asserts on every lookup, and 'upcie perf' times the
# lookup as a consumer built with NDEBUG runs it
upcie_bin = executable(
  'upcie',
  ['upcie.c', 'upcie_conform.c', 'upcie_perf.c', tools_config_h],
  include_directories: include_directories('../include'),
  c_args: ['-DNDEBUG'],
  install: not get_option('skip-install'),
)

# The built-ins of tools/upcie.c, in the order of g_cli_builtins; a program
# installed for the front-end under one of these names would never run
frontend_builtins = ['conform', 'perf', 'test']
foreach name : get_variable('upcie_libexec_names', [])
  if frontend_builtins.contains(name.substring(6))
    error('@0@ would be run as \'upcie @1@\', which is a command of upcie itself'.format(
      name, name.substring(6)))
  endif
endforeach

subdir('tests')
