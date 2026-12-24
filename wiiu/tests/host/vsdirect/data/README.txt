Data of the vsdirect tests (direct GX2 vertex compiler, gx2_vsdirect). Compiled shader programs only, no game files.

programs.txt       the 74 PICA vertex programs of the shader configs Azahar logged (diag key shcfg=1) in MK7, NSMB2,
                   Pokemon OR and SM3DL: per program the r700 front end's input (i9::VsInput fields: entry, outputs,
                   semantic map, load flags, code and swizzle words) and CafeGLSL 0.3.0's GX2VertexShader register values
                   for the GLSL Azahar generates; first line: the varying semantic ids CafeGLSL gives the 7 varyings.
t1_cafe_units.txt  CafeGLSL 0.3.0's disassembly of those 74 programs, normalised (no address / group columns) and cut to
                   1.1 MB: every unique CF line, fetch and ALU group (with its literals) that brings a new opcode, slot,
                   flag, bank swizzle, operand or CF form (460), then every 2nd of the other unique ones (7,896 of 15,523
                   unique units; the full text is 8.4 MB). Lines: C w0 w1 op rest | V w0 w1 w2 VFETCH ... |
                   A w0 w1 slot:MP op operands | L literal.

Made by an exporter tool (not included) on gxlab branch
citra-i9 at d1f0b22 with the x86 CafeGLSL 0.3.0 build; the census tool that logged the configs stays in gxlab.

mhst-gs.txt        the one VS + geometry-shader program pair of Monster Hunter Stories' intro (GD4P dump of a diag build,
                   run b0gs-6818): registers (GD4PR), code and swizzle words (GD4PC), uniforms (GD4PU). Copy of
                   gxlab guests/3ds/i9/data/mhst-gs.txt (branch citra-b2gs, d2f6961); read by gx2/gsgpu_test.cpp.

pokeor-gs.txt      the VS + GS pair of Pokemon Omega Ruby's title smoke (poke-5700, diag GD4P dump of build f377ac5df,
                   run gsdump-f377ac5df): same line format as mhst-gs.txt plus loaders, defaults, streams;
                   read by gx2/gsgpu_test.cpp.

luigi-loops.txt    Luigi's Mansion Dark Moon's 16 vertex configurations the direct compiler refused ("backward jump"):
                   VSDUMP lines (diag key vsdump=1) of a Cemu run of a diag build (5e41cd234, run vslcap-5e41cd234,
                   luigi_dm from boot): per configuration the front end's input (entry, outputs, semantic map, load
                   flags, code and swizzle words, 8 a line). One program (e6c1acbaf68c391d), 16 entry points; read by
                   t5_vsloop_test.cpp (LoadDump).
