"""Minimal IDoc record handling for the bench generators -- independent of erpl_idoc, so the
generated ground truth does not depend on the code under test.

Records are bytes (fixed-width files) or str (line-framed UTF-8 files, widths in characters).
Field positions follow SAP's EDI_DC40 / EDI_DD40 layouts (src/idoc/idoc_format.cpp)."""

CONTROL_LEN = 524
DATA_LEN = 1063
SDATA_OFF = 63

# EDI_DC40 (control record)
C_DOCNUM = (13, 16)
C_SNDPRN = (162, 10)
C_CREDAT = (378, 8)
C_ARCKEY = (434, 70)
# EDI_DD40 (data record header)
D_SEGNAM = (0, 30)
D_DOCNUM = (33, 16)
D_SEGNUM = (49, 6)
D_PSGNUM = (55, 6)
D_HLEVEL = (61, 2)


def split_fixed(image: bytes):
    """The records of a fixed-width IDoc file."""
    out, pos = [], 0
    while pos < len(image):
        n = CONTROL_LEN if image.startswith(b"EDI_DC", pos) else DATA_LEN
        out.append(image[pos:pos + n])
        pos += n
    if pos != len(image):
        raise ValueError("not a fixed-width IDoc image")
    return out


def idocs(records):
    """Group records into IDocs: a control record starts one."""
    out = []
    for r in records:
        if r[:6] in (b"EDI_DC", "EDI_DC"):
            out.append([r])
        else:
            out[-1].append(r)
    return out


def put(rec, field, value):
    """Place value (left-justified, blank-padded, never cut) into a fixed field of rec."""
    off, length = field
    if len(value) > length:
        raise ValueError(f"{value!r} does not fit {length}")
    pad = b" " if isinstance(rec, bytes) else " "
    return rec[:off] + value + pad * (length - len(value)) + rec[off + length:]


def put_num(rec, field, n):
    off, length = field
    s = str(n).zfill(length)
    return put(rec, field, s.encode() if isinstance(rec, bytes) else s)


def get(rec, field):
    off, length = field
    return rec[off:off + length]
