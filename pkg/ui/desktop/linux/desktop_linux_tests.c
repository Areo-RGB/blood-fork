/* URI-list round-trip tests for pkg/ui/desktop/linux/desktop_linux.c */
#include <stdio.h>
#include <string.h>

int blood_ui_desktop_test_uri_roundtrip(const char *path, char *out, size_t out_cap);
int blood_ui_desktop_test_parse_uri_list(const char *list, char *out, size_t out_cap);

int main(void) {
    char out[512];
    if (!blood_ui_desktop_test_uri_roundtrip("/tmp/clip one.mp4", out, sizeof(out))) return 1;
    if (strcmp(out, "/tmp/clip one.mp4") != 0) return 2;

    if (!blood_ui_desktop_test_uri_roundtrip("/tmp/a+b#c.mov", out, sizeof(out))) return 3;
    if (strcmp(out, "/tmp/a+b#c.mov") != 0) return 4;

    int n = blood_ui_desktop_test_parse_uri_list(
        "# comment\r\nfile:///tmp/one.txt\r\nfile://localhost/tmp/two.txt\r\nhttp://example.com/x\r\n",
        out, sizeof(out));
    if (n <= 0) return 5;
    if (strcmp(out, "/tmp/one.txt") != 0) return 6;
    if (strcmp(out + strlen("/tmp/one.txt") + 1u, "/tmp/two.txt") != 0) return 7;

    n = blood_ui_desktop_test_parse_uri_list("file:///tmp/space%20name.mkv\n", out, sizeof(out));
    if (n <= 0) return 8;
    if (strcmp(out, "/tmp/space name.mkv") != 0) return 9;

    puts("desktop_linux_tests=ok");
    return 0;
}
