SOURCES = {
    'jsoncpp': ('https://github.com/open-source-parsers/jsoncpp.git', '8190e061bc2d95da37479a638aa2c9e483e58ec6'),
}
BINARY = 'jsoncpp_oracle'
DOCUMENTS = (
    'devtools/agent_vmw7.json',
    'devtools/agent_vmxp.json',
    'test/data/legacy_test_array_07.json',
    'test/data/legacy_test_large_01.json',
    'test/data/legacy_test_string_02.json',
)


def build(ctx):
    ctx.cmake(ctx.case_dir, BINARY, options={'JSONCPP_SOURCE_DIR': ctx.sources['jsoncpp']})


def command(ctx, run_dir):
    return [ctx.build_dir / BINARY, *(ctx.sources['jsoncpp'] / name for name in DOCUMENTS)]
