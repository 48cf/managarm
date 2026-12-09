# The kernel unwinds user stacks via frame pointers, so this test must keep them,
# including in leaf functions (otherwise the caller of a leaf is skipped).
executable('uprof-test', 'src/main.cpp',
	dependencies : [ helix_dep ],
	cpp_args : [ '-fno-omit-frame-pointer', '-mno-omit-leaf-frame-pointer' ],
	install : true
)
