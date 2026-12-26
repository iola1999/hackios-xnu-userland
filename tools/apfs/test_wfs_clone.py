#!/usr/bin/env python3
"""Exercise the kernel writer and inspect physical mappings after each reopen."""
import os
import struct
import subprocess
import tempfile

import apfs
from test_wfs_random import BS, TOOL, apfsck, clone, gen_bytes, image_state, make_base


def run(image, script):
    out = subprocess.check_output([TOOL, 'do', image, '-'], input=script, text=True)
    for line in out.splitlines():
        if line[:1].isdigit():
            assert line.split()[2] == 'ok', line
    rc, reason = apfsck(image)
    assert rc == 0, reason


def layout(image, paths):
    c = apfs.Container(image)
    try:
        v = apfs.pick_volume(c, None)
        refs = {}
        for k, val in apfs.Btree(c.blocks, v.extentref_tree_oid).iter_from(lambda key: False):
            p = int.from_bytes(k, 'little') & ((1 << 60) - 1)
            length, _, count = struct.unpack('<QQI', val)
            for block in range(p, p + (length & ((1 << 60) - 1))):
                refs[block] = count
        mapping = {}
        for path in paths:
            ino = v.inode(v.lookup(path)[0])
            mapping[path] = [p + j if p else 0 for _, n, p in v.extents(ino.private_id)
                             for j in range(n // BS)]
        return mapping, refs
    finally:
        c.close()


def test_clone(image):
    payload = gen_bytes(23, 6 * BS - 41)
    run(image, f'create /src 0644\nwrite /src 0 23 {len(payload)}\n'
               'setxattr /src com.apple.ResourceFork 7 8193\nclone /src /b\nclone /b /c\n')
    layout1, refs = layout(image, ['/src', '/b', '/c'])
    initial = layout1['/src']
    assert initial == layout1['/b'] == layout1['/c'] and all(refs[p] == 3 for p in initial)
    run(image, f'write /b {2 * BS - 3} 17 13\ntruncate /c {3 * BS + 1}\n'
               'rmxattr /b com.apple.ResourceFork\n')
    layout2, refs = layout(image, ['/src', '/b', '/c'])
    assert layout2['/src'] == initial and layout2['/c'] == initial[:4]
    assert [p for p, q in zip(initial, layout2['/b']) if p != q] == initial[1:3]
    assert [refs[p] for p in initial] == [3, 2, 2, 3, 2, 2]
    state = image_state(image)
    assert state['/src'][4] == payload and state['/c'][4] == payload[:3 * BS + 1]
    assert state['/b'][4] == payload[:2 * BS - 3] + gen_bytes(17, 13) + payload[2 * BS + 10:]
    assert state['/src'][5]['com.apple.ResourceFork'] == gen_bytes(7, 8193) and not state['/b'][5]
    run(image, f'truncate /c {4 * BS}\nunlink /src\nwrite /b 0 19 {BS}\nclone /b /d2\nunlink /b\n')
    state = image_state(image)
    assert state['/c'][4] == payload[:3 * BS + 1] + bytes(BS - 1)
    assert state['/d2'][4][:BS] == gen_bytes(19, BS)
    run(image, 'unlink /c\nunlink /d2\n')
    _, refs = layout(image, [])
    assert not set(initial).intersection(refs)


def test_fragmented(work, base):
    image = os.path.join(work, 'fragmented.apfs')
    clone(base, image)
    # A single logical run spans several leaves of the reference tree after the split.
    n = 480
    script = f'create /whole 0600\nwrite /whole 0 5 {n * BS}\nclone /whole /part\ncommit\n'
    script += ''.join(f'write /part {i * BS} 11 1\n' for i in range(0, n, 2))
    run(image, script + 'clone /whole /third\n')
    files, refs = layout(image, ['/whole', '/part', '/third'])
    assert files['/whole'] == files['/third']
    assert [refs[p] for p in files['/whole']] == [2, 3] * (n // 2)
    run(image, 'unlink /whole\ntruncate /part 8191\nunlink /third\n')
    files, refs = layout(image, ['/part'])
    assert all(refs[p] == 1 for p in files['/part'])
    assert image_state(image)['/part'][4] == gen_bytes(11, 1) + gen_bytes(5, 8191)[1:]


def test_checkpoint(work, base, committed):
    image = os.path.join(work, 'shared.apfs')
    clone(base, image)
    # Only the destination survives the transaction. A cut must leave the old source intact.
    create = 'clone /one /two\n'
    run(image, f'create /one 0600\nwrite /one 0 2 {BS}\n' + (create if committed else ''))
    script = ('' if committed else create) + 'unlink /one\nwrite /two 0 3 4096\n'
    cut = os.path.join(work, 'cut.apfs')
    for n in range(1000):
        clone(image, cut)
        r = subprocess.run([TOOL, '--fail-after', str(n), 'do', cut, '-'],
                           input=script, text=True, capture_output=True)
        rc, reason = apfsck(cut, crashed=True)
        assert rc == 0, reason
        state = image_state(cut)
        if '/one' in state:
            assert state['/one'][4] == gen_bytes(2, BS), n
            assert ('/two' in state) == committed
            if committed:
                assert state['/two'][4] == state['/one'][4], n
        else:
            assert state['/two'][4] == gen_bytes(3, BS), n
        if r.returncode == 0:
            assert '/one' not in state
            print(f'clone isolation across {n} write boundaries passed')
            return
    raise AssertionError('did not reach the end of the transaction')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp:
        volume = make_base(tmp, False)
        test_clone(volume)
        test_fragmented(tmp, volume)
        test_checkpoint(tmp, volume, False)
        test_checkpoint(tmp, volume, True)
