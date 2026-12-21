"""Small CPU-only controls for the Paulownia Mall visibility checker."""

import unittest

import numpy as np

from check_ao_materials import check_mesh_visibility


class VisibilityTest(unittest.TestCase):
    def test_one_bad_mesh_cannot_hide_in_a_good_average(self):
        ids = np.repeat([31, 9], [50_000, 800])
        values = np.where(ids == 31, 0.55, 0.0)
        self.assertGreater(values.mean(), 0.5)
        with self.assertRaisesRegex(ValueError, "mesh 9 "):
            check_mesh_visibility(ids, values, True, 3840 * 2160)
        values[ids == 9] = 0.75
        self.assertEqual(check_mesh_visibility(ids, values, True, 3840 * 2160), 2)
        values[ids == 9] = 1
        with self.assertRaisesRegex(ValueError, "mesh 9 "):
            check_mesh_visibility(ids, values, True, 3840 * 2160)

    def test_opaque_control_and_smaller_frame(self):
        ids = np.repeat([77, 3, 45], [1_000, 200, 3])
        values = np.where(ids == 45, 1.0, 0.0)
        self.assertEqual(check_mesh_visibility(ids, values, False, 1920 * 1080), 2)
        values[ids == 3] = 0.5
        with self.assertRaisesRegex(ValueError, "mesh 3 "):
            check_mesh_visibility(ids, values, False, 1920 * 1080)
        with self.assertRaisesRegex(ValueError, "multiple visible meshes"):
            check_mesh_visibility(ids, values, False, 3840 * 2160)


if __name__ == "__main__":
    unittest.main()
