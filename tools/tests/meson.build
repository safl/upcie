python3 = find_program('python3', required: false)
if python3.found()
  test(
    'upcie front-end',
    python3,
    args: [files('test_frontend.py'), upcie_bin] + frontend_builtins,
  )
endif
