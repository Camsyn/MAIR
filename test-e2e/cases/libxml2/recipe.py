SOURCES = {'libxml2': ('https://gitlab.gnome.org/GNOME/libxml2.git', '962bd10d01151d29190567e2d15ccf641be55063')}
BINARY = 'xmllint'


def build(ctx):
    ctx.cmake(ctx.sources['libxml2'], BINARY, options={
        'BUILD_SHARED_LIBS': 'OFF',
        'LIBXML2_WITH_PROGRAMS': 'ON',
        'LIBXML2_WITH_THREADS': 'ON',
        'LIBXML2_WITH_XPATH': 'ON',
        'LIBXML2_WITH_PYTHON': 'OFF',
        'LIBXML2_WITH_TESTS': 'OFF',
    })


def command(ctx, run_dir):
    query = ('/catalog[count(book)=2 and book[1]/@id="a" and book[1]/title="Salt & Pepper" '
             'and book[2]/@id="b" and sum(book/@pages)=240]/@edition[.="spring"]')
    return [ctx.build_dir / BINARY, '--xpath', query, ctx.case_dir / 'catalog.xml']
