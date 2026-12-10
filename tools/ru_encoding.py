"""Character and byte mappings for the generated Russian font set."""
from pathlib import Path

ALPHABET = (
    "АБВГДЕЁЖЗИЙКЛМНОПРСТУФХЦЧШЩЪЫЬЭЮЯ"
    "абвгдеёжзийклмнопрстуфхцчшщъыьэюя"
)
EXTRA_LATIN = 'äöüÄÖÜß' + 'àâçéèêëîïôùûÀÇÉÈÊÔÂ'
EXTRA_FIRST_GLYPH = 0x98
EXTRA_GLYPHS = {char: EXTRA_FIRST_GLYPH + index for index, char in enumerate(EXTRA_LATIN)}
FIRST_GLYPH = 0xD4
FIELD_FIRST_GLYPH = 0x98
FONT_GLYPH_COUNT = 0x1C0
CHARLIST_PREFIX = bytes.fromhex("82a382a482a582a682a782a882a9")


def glyph_index(index):
    if not 0 <= index < len(ALPHABET):
        raise ValueError("Russian glyph index out of range: %d" % index)
    if index < 32:
        return FIRST_GLYPH + index
    if index < 64:
        return 0x114 + index - 32
    return 0x154 + index - 64


GLYPHS = {char: glyph_index(index) for index, char in enumerate(ALPHABET)}


def pair_bytes(char):
    """Script/system pair; the game's F0 decoder selects glyph lead + 0x90."""
    glyph = GLYPHS[char]
    return bytes((glyph - 0x90, 0xF0))


def wide_unit(char):
    """u16 wide-font code, using the regular 0x20-biased glyph code."""
    return GLYPHS[char] + 0x20


def _field_entries(gr3_path):
    """Read the complete character-list suffix, including duplicate SJIS codes."""
    data = Path(gr3_path).read_bytes()
    start = data.find(CHARLIST_PREFIX)
    if start < 0:
        raise ValueError("field character list not found in GR3.MDT")
    needed = max(GLYPHS.values()) - FIELD_FIRST_GLYPH + 1
    items = []
    # The list ends in NUL padding before the next subfile. Do not stop after
    # the last primary RU slot: E079 appears again nine slots after ю.
    raw = data[start:start + 65536].split(b"\0", 1)[0]
    for line in raw.split(b"\r\n"):
        if not line or len(line) % 2:
            break
        items.extend(line[i:i + 2] for i in range(0, len(line), 2))
    if len(items) < needed:
        raise ValueError("field character list is shorter than the Russian glyph set")
    return items[:FONT_GLYPH_COUNT - FIELD_FIRST_GLYPH]


def field_codes(gr3_path):
    items = _field_entries(gr3_path)
    return {
        char: items[glyph - FIELD_FIRST_GLYPH]
        for char, glyph in GLYPHS.items()
    }


def field_aliases(gr3_path):
    """Extra bitmap slots reachable through the same SJIS code as a RU letter.

    The game sorts the whole list and uses binary search, so a duplicate code
    can select either original slot. Patch every alias without changing the
    primary glyph IDs used by dialogues, wide strings, battle and radio.
    """
    items = _field_entries(gr3_path)
    occupied = set(GLYPHS.values()) | {g + 0x20 for g in GLYPHS.values()} | set(EXTRA_GLYPHS.values())
    aliases = {}
    for char, glyph in GLYPHS.items():
        code = items[glyph - FIELD_FIRST_GLYPH]
        slots = tuple(FIELD_FIRST_GLYPH + i for i, other in enumerate(items)
                      if other == code and FIELD_FIRST_GLYPH + i != glyph)
        for slot in slots:
            if slot in occupied:
                raise ValueError("field alias for %r overlaps a reserved glyph: 0x%03X" % (char, slot))
        if slots:
            aliases[char] = slots
    return aliases


def field_bytes(char, codes):
    return codes[char]
