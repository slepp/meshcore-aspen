"""The Hew release in CI matches the one documented for Willow."""

import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RELEASE = re.compile(r"hew-v([0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?)-linux-x86_64\.tar\.gz")


class HewPinTest(unittest.TestCase):
    def test_workflow_and_guide_name_the_same_release(self):
        workflow = (ROOT / ".github/workflows/check.yml").read_text()
        guide = (ROOT / "hosts/willow/docs/LIBRARIES.md").read_text()
        sdk = RELEASE.search(workflow)
        self.assertIsNotNone(sdk, "check.yml must pin the Hew SDK release archive")
        documented = re.search(r"Use Hew ([0-9]+\.[0-9]+\.[0-9]+(?:-[0-9A-Za-z.-]+)?)\b", guide)
        self.assertIsNotNone(documented, "LIBRARIES.md must name the compatible Hew release")
        self.assertEqual(sdk.group(1), documented.group(1))


if __name__ == "__main__":
    unittest.main()
