import hashlib


SOURCES = {
    'sqlite-amalgamation': ('https://sqlite.org/2020/sqlite-amalgamation-3330000.zip',
                            'b34f4c0c0eefad9a7e515c030c18702e477f4ef7d8ade6142bdab8011b487ac6'),
    'sqlite-src': ('https://sqlite.org/2020/sqlite-src-3330000.zip',
                   '90bf7604a5aa26deece551af7a665fd4ce3d854ea809899c0e4bb19a69d609b8'),
}
BINARY = 'speedtest1'
RESULT_SHA256 = '6db359a50bc1c3f9606b73a1dd92f29a814781c3e0be612b361d241e69969481'
SCRIPTS = ('crud_transaction.sql', 'cte_window.sql', 'index_trigger_upsert.sql', 'join_group.sql')


def build(ctx):
    ctx.cmake(ctx.case_dir, [BINARY, 'sqlite3_oracle'], options={
        'SQLITE3_AMALGAMATION_DIR': ctx.sources['sqlite-amalgamation'],
        'SQLITE3_SOURCE_DIR': ctx.sources['sqlite-src'],
    })


def command(ctx, run_dir):
    return [ctx.build_dir / BINARY, '--memdb', '--testset', 'main', '--size', '1', '--verify']


def check(ctx, run_dir):
    sql = '\n'.join((ctx.case_dir / 'seeds' / name).read_text(encoding='utf-8') for name in SCRIPTS)
    ctx.run([ctx.build_dir / 'sqlite3_oracle', sql], cwd=run_dir)
    output = run_dir / 'speedtest-results.bin'
    ctx.run([*command(ctx, run_dir), '--output', output], cwd=run_dir)
    actual = hashlib.sha256(output.read_bytes()).hexdigest()
    if actual != RESULT_SHA256:
        raise ValueError(f'SQLite speedtest result SHA-256: expected {RESULT_SHA256}, got {actual}')
