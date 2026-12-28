#include <memory.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

typedef struct tagBITMAPFILEHEADER {
    uint16_t bfType;
    uint32_t bfSize;
    uint16_t bfReserved1;
    uint16_t bfReserved2;
    uint32_t bfOffBits;
} __attribute__((packed)) BITMAPFILEHEADER, *PBITMAPFILEHEADER;

typedef struct tagBITMAPINFOHEADER {
    uint32_t biSize;
    uint32_t biwidth;
    uint32_t biheight;
    uint16_t biPlanes;
    uint16_t biBitCount;
    uint32_t biCompression;
    uint32_t biSizeImage;
    uint32_t biXPelsPerMeter;
    uint32_t biYPelsPerMeter;
    uint32_t biClrUsed;
    uint32_t biClrImportant;
} __attribute__((packed)) BITMAPINFOHEADER, *PBITMAPINFOHEADER;

typedef struct tagRGBQUAD {
    uint8_t rgbBlue;
    uint8_t rgbGreen;
    uint8_t rgbRed;
    uint8_t rgbReserved;
} __attribute__((packed)) RGBQUAD;

bool lve_screenshot_save_bmp_file(const uint8_t* image, uint32_t w, uint32_t h, uint32_t bpp, const char* filename) {
    BITMAPFILEHEADER tBmpFileHead;
    BITMAPINFOHEADER tBmpInfoHead;

    uint32_t dwSize;

    memset(&tBmpFileHead, 0, sizeof(BITMAPFILEHEADER));
    memset(&tBmpInfoHead, 0, sizeof(BITMAPINFOHEADER));

    FILE* file = fopen(filename, "wb");
    if (file == NULL) {
        return false;
    }

    tBmpFileHead.bfType = 0x4d42;
    tBmpFileHead.bfSize = 0x36 + w * h * (bpp / 8);
    tBmpFileHead.bfOffBits = 0x00000036;

    tBmpInfoHead.biSize = 0x00000028;
    tBmpInfoHead.biwidth = w;
    tBmpInfoHead.biheight = h;
    tBmpInfoHead.biPlanes = 0x0001;
    tBmpInfoHead.biBitCount = bpp;
    tBmpInfoHead.biCompression = 0;
    tBmpInfoHead.biSizeImage = w * h * (bpp / 8);
    tBmpInfoHead.biXPelsPerMeter = 0;
    tBmpInfoHead.biYPelsPerMeter = 0;
    tBmpInfoHead.biClrUsed = 0;
    tBmpInfoHead.biClrImportant = 0;

    bool success = fwrite(&tBmpFileHead, sizeof(tBmpFileHead), 1, file) == 1 &&
        fwrite(&tBmpInfoHead, sizeof(tBmpInfoHead), 1, file) == 1;

    dwSize = w * bpp / 8;
    for (uint32_t row = h; success && row > 0; row--) {
        success = fwrite(image + (row - 1) * dwSize, dwSize, 1, file) == 1;
    }

    return fclose(file) == 0 && success;
}
