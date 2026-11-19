SOURCES = {
    're2': ('https://github.com/google/re2.git', '2da0056814cf180480a19f5cf811e7e1c054bf6d'),
    'abseil-cpp': ('https://github.com/abseil/abseil-cpp.git', 'ef2fc625b473701dc9fa67661fdac37ebbb3e2d8'),
}
BINARY = 're2_oracle'


def build(ctx):
    ctx.cmake(ctx.case_dir, BINARY, options={
        'RE2_SOURCE_DIR': ctx.sources['re2'],
        'ABSL_SOURCE_DIR': ctx.sources['abseil-cpp'],
    })


def command(ctx, run_dir):
    return [ctx.build_dir / BINARY]
