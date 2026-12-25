test_stats = executable(
  'test_stats',
  sources: ['test_stats.c'],
  dependencies: [bnm_core_dep],
  c_args: common_c_args,
)
test('stats', test_stats)

test_output = executable(
  'test_output',
  sources: ['test_output.c'],
  dependencies: [bnm_core_dep],
  c_args: common_c_args,
)
test('output', test_output)
