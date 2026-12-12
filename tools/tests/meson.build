python3 = find_program('python3', required: false)
if python3.found()
  test(
    'upcie front-end',
    python3,
    args: [files('test_frontend.py'), upcie_bin] + frontend_builtins,
    env: {
      'UPCIE_COMMAND_DOC': meson.project_source_root() / 'docs' / 'src' / 'upcie-command.md',
      'UPCIE_VERSION': meson.project_version(),
    },
    timeout: 120,
  )
endif

test(
  'upcie_cli_yaml_str',
  executable('test_cli_yaml_str', 'test_cli_yaml_str.c', include_directories: include_directories('..')),
)
