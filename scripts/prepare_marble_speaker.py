"""Extract AWINIC_SP_RX and AWINIC_SP_TX data from the pinned marble Forte ACDB."""
import hashlib
import struct
from prepare_marble_voice import INPUTS


def _chunks(source):
    name = 'Forte_acdb_cal.acdb'
    data = (source / name).read_bytes()
    if hashlib.sha256(data).hexdigest() != INPUTS[name]:
        raise ValueError('unexpected marble Forte ACDB revision')
    chunks = {}
    offset = 12
    while offset < len(data):
        tag, length = struct.unpack_from('<4sI', data, offset)
        offset += 8
        chunks[tag] = data[offset:offset + length]
        offset += length

    return chunks


def speaker_header(source, output):
    chunks = _chunks(source)
    # CSLU: speaker device SG 0xb0000002, keyless calibration.
    sg, count, key, lut = struct.unpack_from('<4I', chunks[b'CSLU'], 0x1c)
    if (sg, count, key) != (0xb0000002, 2, 0):
        raise ValueError('missing speaker subgraph')
    keys, rows, de, do, _ = struct.unpack_from('<5I', chunks[b'CDLU'], lut)
    entries, = struct.unpack_from('<I', chunks[b'CDDE'], de)
    offsets, = struct.unpack_from('<I', chunks[b'CDDO'], do)
    if keys or rows != 1 or entries != offsets:
        raise ValueError('unexpected speaker parameter table')
    params = {}
    for i in range(entries):
        iid, pid = struct.unpack_from('<II', chunks[b'CDDE'], de + 4 + 8*i)
        if iid != 0x42d3:
            continue
        pos, = struct.unpack_from('<I', chunks[b'CDDO'], do + 4 + 4*i)
        size, = struct.unpack_from('<I', chunks[b'POOL'], pos)
        params[pid] = chunks[b'POOL'][pos + 4:pos + 4 + size]
    payload = params[0x10013d25]
    if (params[0x10013d11] != struct.pack('<I', 1) or len(payload) != 0x4020 or
            hashlib.sha256(payload).hexdigest() != 'fe668e86b90477c5c932fe7150db2242d41060425e46f35d00037c320778a2d0'):
        raise ValueError('unexpected AWINIC_SP_RX profile')
    lines = ['static constexpr uint8_t kAwSpeakerData[] = {']
    for i in range(0, len(payload), 16):
        lines.append('    ' + ','.join(map(str, payload[i:i+16])) + ',')
    text = '\n'.join(lines) + '\n};\n'
    if not output.exists() or output.read_text() != text:
        output.write_text(text)


def feedback_header(source, output):
    """Forte device key 0xa3000009, AWINIC_SP_TX with the original RX control link."""
    chunks = _chunks(source)
    pool = chunks[b'POOL']
    graph = pool[0x13c8:0x15a0]
    if hashlib.sha256(graph).hexdigest() != '9ecc0c81237bd107678f45842d2acd43cff69cee6c253439bb25fe56b28a8d57':
        raise ValueError('unexpected VI subgraph')
    def param(iid, pid, body):
        return struct.pack('<4I', iid, pid, len(body), 0) + body + bytes(-len(body) % 8)
    opened = bytearray()
    at = 0
    while at < len(graph):
        iid, pid, size = struct.unpack_from('<3I', graph, at)
        at += 12
        opened.extend(param(iid, pid, graph[at:at+size]))
        at += (size + 7) & ~7
    # Tertiary TDM source, same clock, frame sync and bit delay as the sink.
    config = bytearray(param(0x4308, 0x0800101b, struct.pack('<IIHHI6H', 0, 2, 1, 1, 3, 4, 32, 0, 0, 1, 0)))
    keys, count, de, do, _ = struct.unpack_from('<5I', chunks[b'CDLU'], 0x2f5c)
    entries, = struct.unpack_from('<I', chunks[b'CDDE'], de)
    if (keys, count, entries) != (0, 1, 10):
        raise ValueError('invalid VI calibration')
    for i in range(entries):
        iid, pid = struct.unpack_from('<II', chunks[b'CDDE'], de+4+8*i)
        pos, = struct.unpack_from('<I', chunks[b'CDDO'], do+4+4*i)
        size, = struct.unpack_from('<I', pool, pos)
        config.extend(param(iid, pid, pool[pos+4:pos+4+size]))
    lines = []
    for name, blob in [('kViOpen', opened), ('kViConfig', config)]:
        lines.append('static constexpr uint8_t ' + name + '[] = {')
        for i in range(0, len(blob), 16):
            lines.append('    ' + ','.join(map(str, blob[i:i+16])) + ',')
        lines.append('};')
    text = '\n'.join(lines)+'\n'
    if not output.exists() or output.read_text() != text:
        output.write_text(text)
