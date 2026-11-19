SOURCES = {'libpng': ('https://github.com/pnggroup/libpng.git', '92c853c34e41570504baa48b8a8169e53b188324')}
BINARY = 'pngtest'


def build(ctx):
    ctx.cmake(ctx.case_dir, BINARY, options={'LIBPNG_SOURCE_DIR': ctx.sources['libpng']})


def command(ctx, run_dir):
    return [ctx.build_dir / BINARY, '--strict', ctx.sources['libpng'] / 'pngtest.png']
