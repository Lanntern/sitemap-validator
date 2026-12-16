"""Regression checks for publication ordering and update channel version parsing."""
import base64
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import update_feeds as feeds


class UpdateFeedsTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.manifest = b"site-audit-windows-x64-v1 0.4.11\n"
        self.signature = bytes(range(64))
        (self.directory / "windows-x64.txt").write_bytes(self.manifest)
        (self.directory / "windows-x64.txt.sig").write_bytes(self.signature)
        self.appcast = b"""<rss xmlns:sparkle="http://www.andymatuschak.org/xml-namespaces/sparkle">
          <channel><item><sparkle:shortVersionString>0.4.11</sparkle:shortVersionString></item></channel>
        </rss>"""
        (self.directory / feeds.MACOS).write_bytes(self.appcast)

    def test_platform_payloads(self):
        windows = feeds.source_payloads("windows", self.directory)
        self.assertEqual(windows, {feeds.WINDOWS: base64.b64encode(self.signature) + b"\n" + self.manifest})
        self.assertEqual(feeds.source_payloads("macos", self.directory), {feeds.MACOS: self.appcast})
        for name, payload in feeds.source_payloads("both", self.directory).items():
            self.assertEqual(feeds.feed_version(name, payload), (0, 4, 11))

    def test_first_platform_release_requires_migration(self):
        with patch.object(feeds, "current_feed", return_value=None):
            feeds.preflight("both", "0.4.11")
            with self.assertRaisesRegex(ValueError, "combined migration"):
                feeds.preflight("windows", "0.4.11")

    def test_latest_feed_cannot_move_backward(self):
        with patch.object(feeds, "current_feed", side_effect=feeds.source_payloads("both", self.directory).get):
            with self.assertRaisesRegex(ValueError, "newer release"):
                feeds.preflight("macos", "0.4.10")


if __name__ == "__main__":
    unittest.main()
