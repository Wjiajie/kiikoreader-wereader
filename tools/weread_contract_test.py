"""Offline checks for the S31 WeRead integration. Run from either source layout."""
from pathlib import Path
import unittest

root = Path(__file__).resolve().parents[1]


def src(name):
    return (root / "main" / name).read_text(encoding="utf-8")


class WeReadContracts(unittest.TestCase):
    def test_shelf_never_downloads_images(self):
        core = src("book/weread.c")
        sync = core.split("static bool sync_shelf(void) {")[1].split("static bool check_session")[0]
        self.assertFalse(any(x in sync for x in ("sync_covers(", "image_entry(", "wr_http(book")))
        self.assertNotIn("封面已下载", src("apps/app_weread.c"))
        self.assertEqual(src("book/weread_epub.c").count("image_entry(&zip, opf, book->cover"), 1)

    def test_cold_boot_uses_durable_credentials(self):
        enter = src("apps/app_transfer.c").split("else if (s_wifi_setup_requested) {")[1].split("s_wifi_settings_only = false;")[0]
        self.assertIn("read_pico_transfer_get_saved_wifi", enter)
        self.assertIn("s_wifi_return_on_connect &&", enter)

    def test_one_http_path(self):
        self.assertNotIn("http_request_reusable(", src("book/weread.c"))


if __name__ == "__main__":
    unittest.main()
