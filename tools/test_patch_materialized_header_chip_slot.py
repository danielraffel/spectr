"""Regression coverage for the header slot in both materialized formats."""

import json
import unittest

import patch_materialized_header_chip_slot as patch


HEADER = (("div", 0), ("div", 1))
CLUSTER = HEADER + (("div", 5),)
# Captured left and width before and after the patch, in design pixels.
BINDINGS = (
    (HEADER + (("div", 2),), (839.46875, 4), (813.46875, 4)),
    (HEADER + (("div", 3),), (858.46875, 120), (832.46875, 120)),
    (HEADER + (("div", 4),), (1052.46875, 1), (1026.46875, 1)),
    (CLUSTER, (1071.46875, 228.53125), (1044.46875, 171.53125)),
    (CLUSTER + (("span", 1),), (87.03125, 6.5), (84.03125, 6.5)),
    (CLUSTER + (("span", 2),), (99.53125, 65), (93.53125, 65)),
    (CLUSTER + (("span", 3),), (170.53125, 6.5), (93.53125, 6.5)),
    (CLUSTER + (("span", 4),), (183.03125, 45.5), (93.53125, 45.5)),
)
HTML = (
    'right: 12, top: 9.5, width: mixing ? 52 : 76, boxSizing: "border-box", '
    'display: "inline-flex", alignItems: "center", justifyContent: "center", gap: 6,\n'
    '      padding: "3px 8px", borderRadius: 3,\n'
    'minWidth: 84, marginRight: 64, fontFamily:'
)


def bindings(use_patched_geometry=False):
    return [
        {
            "path": [{"tag": tag, "index": index} for tag, index in path],
            "box": {
                "left": (after if use_patched_geometry else before)[0],
                "top": 9,
                "width": (after if use_patched_geometry else before)[1],
                "height": 20,
            },
        }
        for path, before, after in BINDINGS
    ]


def runtime_source(*states):
    # The captured runtime writes spaces inside object braces.
    return json.dumps(states).replace("{", "{ ").replace("}", " }")


class HeaderChipSlotTest(unittest.TestCase):
    def test_apply_to_document_and_every_runtime_state(self):
        original = bindings()
        document = {"html": HTML, "layout_bindings": original}
        source = runtime_source(original, original)
        expected = bindings(use_patched_geometry=True)
        self.assertNotEqual(original, expected)

        self.assertTrue(patch.apply_document(document))
        runtime, changed = patch.apply_runtime_js(source)
        self.assertTrue(changed)
        self.assertEqual(document["layout_bindings"], expected)
        self.assertEqual(json.loads(runtime), [expected, expected])
        self.assertIn('width: mixing ? 52 : 84, whiteSpace: "nowrap"', document["html"])
        self.assertIn('padding: "3px 6px"', document["html"])
        self.assertIn("minWidth: 78, marginRight: 64", document["html"])
        self.assertNotIn("minWidth: 84", document["html"])

        first_document = json.dumps(document)
        self.assertFalse(patch.apply_document(document))
        self.assertEqual(json.dumps(document), first_document)
        self.assertEqual(patch.apply_runtime_js(runtime), (runtime, False))

    def test_rejects_runtime_with_partially_moved_layout(self):
        source = runtime_source(bindings(), bindings(use_patched_geometry=True))
        with self.assertRaisesRegex(ValueError, "some copies moved and some did not"):
            patch.apply_runtime_js(source)


if __name__ == "__main__":
    unittest.main()
