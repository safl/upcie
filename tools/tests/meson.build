# test_cli_argv0 prints its argv[0], which a script cannot print: the kernel
# runs the interpreter of a script with the script's path in place of argv[0]
test_cli_argv0 = executable('test_cli_argv0', 'test_cli_argv0.c')

python3 = find_program('python3', required: false)
if python3.found()
  test(
    'upcie front-end',
    python3,
    args: [files('test_frontend.py'), upcie_bin] + frontend_builtins,
    env: {
      'UPCIE_CLI_DOC': meson.project_source_root() / 'docs' / 'src' / 'upcie-cli.md',
      'UPCIE_VERSION': meson.project_version(),
      'UPCIE_TEST_ARGV0': test_cli_argv0.full_path(),
    },
    depends: test_cli_argv0,
    timeout: 120,
  )
endif

test(
  'upcie_cli_yaml_str',
  executable('test_cli_yaml_str', 'test_cli_yaml_str.c', include_directories: include_directories('..')),
)

test(
  'upcie env mounts',
  executable('test_env_mounts', 'test_env_mounts.c', include_directories: include_directories('..')),
)
