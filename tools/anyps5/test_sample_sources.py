import struct
import unittest

from sample_sources import descriptor_sources


class SampleSourceTests(unittest.TestCase):
    def setUp(self):
        self.direct = (0x010000, 1, 2, 3, 4, 5, 6, 7)
        self.table = (0x020000, 1, 2, 3, 4, 5, 6, 7)
        self.sampler = (0x92, 0xfff000, 0x5000000, 0)
        self.users = self.direct + self.sampler + (0x1000, 0)
        self.reflection = {"bindings": [
            {"role": 1, "set": 0, "binding": 68, "count": 3,
             "guest_descriptor": self.table + self.direct + (0,) * 8, "image_samplers": [1, 1, 1]},
            {"role": 2, "set": 0, "binding": 122, "count": 1, "guest_descriptor": self.sampler},
        ]}
        self.abi = {"resources": [
            {"set": 0, "binding": 68, "metal_namespace": "texture", "element_indices": [2, 3, 4]},
            {"set": 0, "binding": 122, "metal_namespace": "sampler", "element_indices": [6]},
        ]}

    def resolve(self, table):
        return descriptor_sources(self.users, self.reflection, self.abi, (0,), (8,), ((12, 32),),
                                  lambda address, count: table if address == 0x1000 and count == 32 else b"")

    def test_reflected_order_and_descriptor_origins(self):
        binding = self.resolve(struct.pack("<8I", *self.table))
        self.assertEqual([t["source"] for t in binding["textures"]], ["table", "direct", "null"])
        self.assertEqual([t["metal_texture_index"] for t in binding["textures"]], [2, 3, 4])
        self.assertEqual([t["sampler_indices"] for t in binding["textures"]], [[6], [6], [6]])

    def test_short_or_wrong_source_rejects(self):
        for table, error in [(b"", "descriptor_table_not_owned"), (bytes(32), "unowned_or_ambiguous")]:
            with self.subTest(error=error), self.assertRaisesRegex(ValueError, error):
                self.resolve(table)

    def test_bad_sampler_mask_rejects(self):
        self.reflection["bindings"][0]["image_samplers"][1] = 2
        with self.assertRaisesRegex(ValueError, "invalid_reflected_image_sampler_mask"):
            self.resolve(struct.pack("<8I", *self.table))


if __name__ == "__main__":
    unittest.main()
