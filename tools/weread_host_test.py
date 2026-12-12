"""Exercise the firmware parsers, ZIP writer, resume files and STA controller with fake I/O."""
import os
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory
import xml.etree.ElementTree as ET
import zipfile

root = Path(__file__).resolve().parents[1]
book = root / 'main/book'
managed = Path(os.environ.get('WR_MANAGED', root / 'build/boards/metalio47/source/managed_components')).resolve()
zlib = managed / 'espressif__zlib/zlib'
cjson = managed / 'espressif__cjson/cJSON'
for source_file in (zlib / 'crc32.c', cjson / 'cJSON.c'):
    if not source_file.is_file():
        raise SystemExit(f'Missing {source_file}. Build metalio47 first or set WR_MANAGED.')

compiler = shutil.which(os.environ.get('CC', 'cc'))
if not compiler:
    raise SystemExit('Set CC to the path of a C compiler or Zig.')
cc = [str(Path(compiler).resolve())]
if Path(compiler).stem.lower() == 'zig':
    cc.append('cc')


def extract(name, start, end=None):
    s = (book / name).read_text(encoding='utf-8')
    i = s.index(start)
    return s[i:s.index(end, i) if end else None] + '\n'


with TemporaryDirectory() as temp:
    base = Path(temp)
    source = extract('weread.c','bool wr_safe(', 'bool wr_cancelled(')
    # Exercise the real shard validation, concatenation and decoder with test-only HTTP and digest hooks.
    source += extract('weread_protocol.c','static bool shard_valid(', 'static bool unsigned_field(').replace(
        'char *wr_chapter_content(', 'char *test_parse_chapter(').replace('wr_http(', 'shard_http(')
    source += extract('weread_checkpoint.c','#define DOWNLOADS')
    source += extract('weread_shelf.c','typedef struct { char *s;')
    source += extract('weread_network.c','static _Atomic wr_network_t')
    source += extract('weread_epub.c','typedef struct { FILE *file','static const cJSON *chapter_array')
    source += extract('weread_epub.c','static bool package_book(', 'bool wr_cache(')
    (base/'wr_impl.inc').write_text(source,encoding='utf-8')
    exe = base/('test.exe' if os.name=='nt' else 'test')
    subprocess.run(cc + ['-std=gnu11','-O1','-Wall','-Wextra','-Werror','-Wno-unused-variable',
        '-I'+str(base),'-I'+str(book),'-I'+str(root/'tools/zip_host_stubs'),'-I'+str(cjson),'-I'+str(zlib),
        '-I'+str(root/'components/read_pico_transfer/include'), str(root/'tools/weread_host_test.c'),
        str(zlib/'crc32.c'), str(cjson/'cJSON.c'), '-o',str(exe),'-lm'],check=True,cwd=base)
    subprocess.run([exe],check=True,cwd=base)
    books = list(base.glob('*.epub'))
    assert len(books) == 5
    for path in books:
        with zipfile.ZipFile(path) as z:
            assert z.testzip() is None
            assert z.namelist()[0]=='mimetype'
            assert len(z.namelist())==len(set(z.namelist()))
            assert z.read('mimetype')==b'application/epub+zip'
            assert z.read('book.opf').count(b'<itemref ')==13
            assert b'i0.jpg' in z.read('book.opf')
            for entry in z.namelist():
                if entry.endswith(('.xhtml','.opf','.xml')):
                    ET.fromstring(z.read(entry))
    print("PASS 5 recovered EPUBs, CRC, XML, spine, cover, no duplicate entries")
