#include "oepl_drawing.hpp"
#include "oepl_compression.hpp"
#include <stdlib.h>
#include <string.h>

#include "common/uzlib/src/uzlib.h"
#if __has_include("common/QRCode/src/qrcode.h")
#include "common/QRCode/src/qrcode.h"
#endif

#define EEPROM_XFER_BLOCKSIZE 512  // shouldn't be any less than 256 bytes probably
#define DRAWITEM_LIST_SIZE 24

struct __attribute__((packed)) imageHeader {
    uint16_t width;
    uint16_t height;
    uint8_t bpp : 4;
    uint8_t reserved : 4;
};

static uint32_t effectiveXRes, effectiveYRes;
static bool drawDirectionRight;
static const GFXfont* current_font = nullptr;
static fontrender* current_fontrender = nullptr;

static drawItem *drawItems[DRAWITEM_LIST_SIZE] = {0};

extern "C" {
#include <stdarg.h>
#include <stdio.h>
#include "oepl-definitions.h"
#include "oepl_flash_driver.h"

void C_setDisplayParameters(bool c_drawDirectionRight, uint32_t c_effectiveXRes, uint32_t c_effectiveYRes)
{
  drawDirectionRight = c_drawDirectionRight;
  effectiveXRes = c_effectiveXRes;
  effectiveYRes = c_effectiveYRes;
}

// C function to printf on the current canvas
void C_epdSetFont(const GFXfont* font) {
  if(current_font != font) {
    if(current_fontrender) {
      delete current_fontrender;
    }
    current_fontrender = new fontrender(font);
  }
  current_font = font;
}

void C_epdPrintf(uint16_t x, uint16_t y, uint8_t color, rotation_t ro, const char *c, ...)
{
  if(current_fontrender) {
    char out_buffer[256];
    va_list lst;
    va_start(lst, c);
    vsnprintf(out_buffer, 255, c, lst);
    va_end(lst);
    current_fontrender->epdPrintf(x, y, color, ro, out_buffer);
  }
}

// C functions to add an image to the current canvas
void C_drawFlashFullscreenImageWithType(uint32_t addr, uint8_t type, uint32_t filesize)
{
  return drawImageWithType(addr, type, filesize);
}

void C_addBufferedImage(uint16_t x, uint16_t y, uint8_t color, rotation_t ro, const uint8_t *image, bool mask)
{
  return addBufferedImage(x, y, color, ro, image, mask);
}

void C_addFlashImage(uint16_t x, uint16_t y, uint8_t color, rotation_t ro, const uint8_t *image)
{
  return addFlashImage(x, y, color, ro, image);
}

void C_addQR(uint16_t x, uint16_t y, uint8_t version, uint8_t scale, const char *c, ...)
{
#if __has_include("common/QRCode/src/qrcode.h")
  char out_buffer[256];
  va_list lst;
  va_start(lst, c);
  vsnprintf(out_buffer, 255, c, lst);
  va_end(lst);

  return addQR(x, y, version, scale, out_buffer);
#endif
}

void C_drawRoundedRectangle(uint16_t xpos, uint16_t ypos, uint16_t width, uint16_t height, uint8_t color)
{
  return drawRoundedRectangle(xpos, ypos, width, height, color);
}

void C_drawMask(uint16_t xpos, uint16_t ypos, uint16_t width, uint16_t height, uint8_t color)
{
  return drawMask(xpos, ypos, width, height, color);
}

void C_renderDrawLine(uint8_t *line, uint16_t number, uint8_t c)
{
  return drawItem::renderDrawLine(line, number, c);
}

void C_flushDrawItems(void) {
  return drawItem::flushDrawItems();
}
}

void addBufferedImage(uint16_t x, uint16_t y, uint8_t color, enum rotation ro, const uint8_t *image, bool mask) {
    drawItem *di = new drawItem;

    di->setRotation(ro);
    if (di->direction ^ drawDirectionRight) {
        int16_t temp = x;
        x = y;
        y = temp;
    }

    uint16_t originalWidthBytes = (((uint16_t *)image)[0]) / 8;
    uint16_t size = 0;
    uint16_t width = ((uint16_t *)image)[0];

    // find out if the original data was aligned in one byte; if not, add a byte
    if (((uint16_t *)image)[0] % 8) originalWidthBytes++;

    // if we're drawing in X direction, we shift the content here. Add extra space for shifting!
    if (!di->direction) {
        width += x % 8;
    }

    // check if the size is aligned in bytes; if not, add an extra for good measure;
    if (width % 8) {
        width /= 8;
        width++;
    } else {
        width /= 8;
    }

    size = width * ((uint16_t *)image)[1];
    size += 2;  // not needed

    uint8_t *im = (uint8_t *)calloc(size, 1);

    for (uint16_t copyY = 0; copyY < ((uint16_t *)image)[1]; copyY++) {
        memcpy(im + (copyY * width), image + 4 + (copyY * originalWidthBytes), originalWidthBytes);

        // if we draw in X direction, we need to shift bytes in the array
        if (!di->direction && (x % 8)) {
            drawItem::shiftBytesRight(im + (copyY * width), x % 8, width);
        }
    }

    di->addItem(im, width * 8, ((uint16_t *)image)[1]);

    di->xpos = x;
    di->ypos = y;
    di->color = color;
    if (mask)
        di->type = drawItem::drawType::DRAW_MASK;
    else
        di->type = drawItem::drawType::DRAW_BUFFERED_1BPP;
    di->checkBounds();
    di->addToList();
}

void addFlashImage(uint16_t x, uint16_t y, uint8_t color, enum rotation ro, const uint8_t *image) {
    drawItem *di = new drawItem;

    di->setRotation(ro);

    if (di->direction ^ drawDirectionRight) {
        int16_t temp = x;
        x = y;
        y = temp;
    }

    di->addItem((uint8_t *)(image + 4), ((uint16_t *)image)[0], ((uint16_t *)image)[1]);

    di->xpos = x;
    di->ypos = y;
    di->color = color;
    di->cleanUp = false;
    di->type = drawItem::drawType::DRAW_BUFFERED_1BPP;
    di->checkBounds();
    di->addToList();
}

void addQR(uint16_t x, uint16_t y, uint8_t version, uint8_t scale, const char *c, ...) {
#if __has_include("common/QRCode/src/qrcode.h")
    char out_buffer[256];
    va_list lst;
    va_start(lst, c);
    vsnprintf(out_buffer, 255, c, lst);
    va_end(lst);

    QRCode qrcode;
    // Allocate a chunk of memory to store the QR code
    uint8_t qrcodeBytes[qrcode_getBufferSize(version)];
    qrcode_initText(&qrcode, qrcodeBytes, version, ECC_LOW, out_buffer);

    drawItem *di = new drawItem;
    di->setRotation(rotation::ROTATE_0);

    uint8_t xbytes = (qrcode.size * scale) / 8;
    if (qrcode.size % 8) xbytes++;

    uint16_t size = xbytes * (qrcode.size * scale);
    uint8_t *im = (uint8_t *)calloc(size + 1, 1);

    uint8_t *qrbuf = im;

    for (uint8_t qry = 0; qry < qrcode.size; qry++) {
        for (uint8_t scale_y = 0; scale_y < scale; scale_y++) {
            for (uint8_t qrx = 0; qrx < qrcode.size; qrx++) {
                for (uint8_t scale_x = 0; scale_x < scale; scale_x++) {
                    if (qrcode_getModule(&qrcode, qrx, qry)) {
                        // Calculate the position in the framebuffer for the scaled pixel
                        uint8_t scaled_qrx = (qrx * scale) + scale_x;
                        uint8_t scaled_qry = (qry * scale) + scale_y;

                        // Calculate the byte and bit positions in the framebuffer
                        uint8_t fb_byte = scaled_qrx / 8;
                        uint8_t fb_bit = 7 - (scaled_qrx % 8);

                        // Set the bit in the framebuffer
                        qrbuf[fb_byte + (scaled_qry * xbytes)] |= (1 << fb_bit);
                    }
                }
            }
        }
    }

    di->addItem(im, xbytes * 8, qrcode.size * scale);

    di->xpos = x;
    di->ypos = y;
    di->color = 0;
    di->type = drawItem::drawType::DRAW_BUFFERED_1BPP;

    di->checkBounds();
    di->addToList();
#endif
}

void drawImageWithType(uint32_t addr, uint8_t type, uint32_t filesize) {
#ifdef DEBUG_DRAWING
    printf("Drawing image of type 0x%02X from location 0x%08X\n", eih.dataType, addr);
#endif
    switch (type) {
        case DATATYPE_IMG_RAW_1BPP: {
            drawItem *di = new drawItem;
            // di->setRotation(ro);
            di->xpos = 0;
            di->ypos = 0;
            di->color = 0;
            di->addItem((uint8_t *)addr, effectiveXRes, effectiveYRes);
            di->type = drawItem::drawType::DRAW_EEPROM_1BPP;
            di->direction = false;
            if (di->mirrorH) {
                di->mirrorH = 0;
                di->mirrorV = !di->mirrorV;
            }
            di->cleanUp = false;
            di->checkBounds();
            di->addToList();
        } break;
        case DATATYPE_IMG_RAW_2BPP: {
            drawItem *di = new drawItem;
            // di->setRotation(ro);
            di->xpos = 0;
            di->ypos = 0;
            di->color = 0;
            di->addItem((uint8_t *)addr, effectiveXRes, effectiveYRes);
            di->type = drawItem::drawType::DRAW_EEPROM_2BPP;
            di->direction = false;
            if (di->mirrorH) {
                di->mirrorH = 0;
                di->mirrorV = !di->mirrorV;
            }
            di->cleanUp = false;
            di->checkBounds();
            di->addToList();
        } break;
        case DATATYPE_IMG_ZLIB: {
#ifdef DEBUG_DRAWING
            printf("DRAW: drawing compressed image\n");
#endif
            drawItem *di = new drawItem;
            decompress **decomp = (decompress **)calloc(sizeof(decompress *) * 2, 1);
            decomp[0] = new decompress;

            di->type = drawItem::drawType::DRAW_COMPRESSED;

            // try to see if we can open the decompression stream
            if (!decomp[0]->openFromFlash(addr, filesize)) {
                printf("DRAW: failed to open\n");
                delete di;
                delete decomp[0];
                free(decomp);
                return;
            }

            di->imageHeaderOffset = decomp[0]->readByte(0);

            struct imageHeader imgheader;
            decomp[0]->getBlock(1, (uint8_t *)&imgheader, sizeof(struct imageHeader));

            di->addItem((uint8_t *)decomp, imgheader.width, imgheader.height);

            di->xpos = 0;
            di->ypos = 0;
            di->direction = false;
            if (di->mirrorH) {
                di->mirrorH = 0;
                di->mirrorV = !di->mirrorV;
            }
            if (imgheader.bpp == 1) di->color = 0;
            if (imgheader.bpp == 2) {
                di->color = 2;
                // open a second decompress stream
                decomp[1] = new decompress;
                decomp[1]->openFromFlash(addr, filesize);
            }
            di->cleanUp = true;
            di->checkBounds();
            di->addToList();
        } break;
        case DATATYPE_IMG_ZLIB_NO_HEADER: {
            // OEPL2 zlib: the same 4-byte length and zlib stream as
            // DATATYPE_IMG_ZLIB above, but the stream inflates to the bare
            // raw 2bpp buffer (as DATATYPE_IMG_RAW_2BPP): no image header,
            // the panel's own size, and always both planes. So: header
            // offset 0, size as the raw case, and two streams (one per plane)
            // as the 2bpp branch above.
            drawItem *di = new drawItem;
            decompress **decomp = (decompress **)calloc(sizeof(decompress *) * 2, 1);
            decomp[0] = new decompress;
            decomp[1] = new decompress;

            di->type = drawItem::drawType::DRAW_COMPRESSED;

            if (!decomp[0]->openFromFlash(addr, filesize) || !decomp[1]->openFromFlash(addr, filesize)) {
                printf("DRAW: failed to open\n");
                delete di;
                delete decomp[0];
                delete decomp[1];
                free(decomp);
                return;
            }

            di->imageHeaderOffset = 0;
            di->addItem((uint8_t *)decomp, effectiveXRes, effectiveYRes);

            di->xpos = 0;
            di->ypos = 0;
            di->direction = false;
            if (di->mirrorH) {
                di->mirrorH = 0;
                di->mirrorV = !di->mirrorV;
            }
            di->color = 2;
            di->cleanUp = true;
            di->checkBounds();
            di->addToList();
        } break;
    }
}

void drawRoundedRectangle(uint16_t xpos, uint16_t ypos, uint16_t width, uint16_t height, uint8_t color) {
    uint16_t widthBytes = width / 8;
    if (width % 8) widthBytes++;
    uint32_t framebufferSize = widthBytes * height;
    uint8_t *framebuffer = (uint8_t *)calloc(framebufferSize + 4, 1);
    if (framebuffer == NULL) {
        return;
    }
    uint8_t frameBufferZerosize = width;
    if ((width % 8) != 0) {
        frameBufferZerosize++;
    }
    ((uint16_t *)framebuffer)[0] = frameBufferZerosize;
    ((uint16_t *)framebuffer)[1] = height;

    framebuffer += 4;
    uint16_t w = width - 1;
    uint16_t x = 1;
    while (w--) {
        framebuffer[(x / 8)] |= (uint8_t)(1 << (7 - ((uint8_t)x % 8)));
        x++;
    }
    for (uint16_t curY = 1; curY < (height - 1); curY++) {
        framebuffer[widthBytes * curY] = 0x80;
        if (width % 8)
            framebuffer[(widthBytes * curY) + widthBytes - 1] = (uint8_t)(1 << (7 - ((uint8_t)width % 8)));
        else
            framebuffer[(widthBytes * curY) + widthBytes - 1] = 0x01;
    }
    w = width - 1;
    x = 1;
    while (w--) {
        framebuffer[(x / 8) + ((height - 1) * widthBytes)] |= (uint8_t)(1 << (7 - ((uint8_t)x % 8)));
        x++;
    }
    framebuffer -= 4;
    addBufferedImage(xpos, ypos, color, rotation::ROTATE_0, framebuffer, DRAW_NORMAL);
    free(framebuffer);
}

void drawMask(uint16_t xpos, uint16_t ypos, uint16_t width, uint16_t height, uint8_t color) {
    uint16_t widthBytes = width / 8;
    if (width % 8) widthBytes++;
    uint32_t framebufferSize = widthBytes * height;
    uint8_t *framebuffer = (uint8_t *)calloc(framebufferSize + 4, 1);
    if (framebuffer == NULL) {
        return;
    }

    ((uint16_t *)framebuffer)[0] = width;
    ((uint16_t *)framebuffer)[1] = height;

    framebuffer += 4;

    for (uint16_t curY = 0; curY < height; curY++) {
        uint16_t w = width;
        uint16_t x = 0;
        while (w--) {
            framebuffer[(x / 8) + (curY * widthBytes)] |= (uint8_t)(1 << (7 - ((uint8_t)x % 8)));
            x++;
        }
    }

    framebuffer -= 4;
    addBufferedImage(xpos, ypos, color, rotation::ROTATE_0, framebuffer, DRAW_INVERTED);
    free(framebuffer);
}

void invert_bytes(uint8_t *array, uint16_t length) {
    for (uint16_t i = 0; i < length; i++) {
        array[i] ^= 0xFF;  // ^ array[i];
    }
}

void invert_reverse_bytes(uint8_t *array, size_t length) {
    size_t i;
    uint8_t temp;

    for (i = 0; i < length / 2; i++) {
        // Swap the bytes at positions i and (length - i - 1)
        temp = array[i];
        array[i] = 0xFF ^ array[length - i - 1];
        array[length - i - 1] = 0xFF ^ temp;
    }
}

void and_array(uint8_t *array1, uint8_t *array2, uint16_t length) {
    for (uint16_t i = 0; i < length; i++) {
        array1[i] &= array2[i];
    }
}

// drawItem (sprite) functions
void drawItem::shiftBytesRight(uint8_t *data, uint8_t shift, uint8_t len) {
    // Ensure the shift value is within bounds (0 to 7)
    shift = shift % 8;

    // Handle the case where shift is 0 or len is 0
    if (shift == 0 || len == 0) {
        return;
    }

    // Loop through the array from right to left
    for (int i = len - 1; i > 0; i--) {
        // Perform the shift by combining bits from the current byte
        // and the next byte to its right
        data[i] = (data[i] >> shift) | (data[i - 1] << (8 - shift));
    }

    // For the leftmost byte, simply shift it to the right
    data[0] >>= shift;
}

uint8_t drawItem::bitReverse(uint8_t byte) {
    byte = ((byte >> 1) & 0x55) | ((byte << 1) & 0xAA);
    byte = ((byte >> 2) & 0x33) | ((byte << 2) & 0xCC);
    byte = (byte >> 4) | (byte << 4);
    return byte;
}

void drawItem::reverseBytes(uint8_t *src, uint8_t src_len) {
    // Check for valid input
    if (src == NULL || src_len == 0) {
        return;
    }

    // Reverse the entire source array
    for (uint8_t i = 0; i < src_len / 2; i++) {
        uint8_t temp = src[i];
        src[i] = src[src_len - i - 1];
        src[src_len - i - 1] = temp;
    }
    // Reverse the bits within the bytes
    for (uint8_t i = 0; i < src_len; i++) {
        src[i] = bitReverse(src[i]);
    }
}

void drawItem::copyWithByteShift(uint8_t *dst, uint8_t *src, uint8_t src_len, uint8_t offset) {
    switch (type) {
        case DRAW_MASK:
            for (uint8_t i = 0; i < src_len; i++) {
                dst[i + offset] &= ~(src[i]);
            }
            break;
        default:
            for (uint8_t i = 0; i < src_len; i++) {
                dst[i + offset] |= src[i];
            }
            break;
    }
}

void drawItem::renderDrawLine(uint8_t *line, uint16_t number, uint8_t c) {
    drawItem *curDrawItem;
    for (uint8_t i = 0; i < DRAWITEM_LIST_SIZE; i++) {
        curDrawItem = drawItems[i];
        if (curDrawItem != nullptr) {
            curDrawItem->getDrawLine(line, number, c);
        }
    }
}

void drawItem::flushDrawItems() {
    drawItem *curDrawItem;
    for (uint8_t i = 0; i < DRAWITEM_LIST_SIZE; i++) {
        curDrawItem = drawItems[i];
        if (curDrawItem != nullptr) {
            delete curDrawItem;
            drawItems[i] = nullptr;
        }
    }
}

void drawItem::getXLine(uint8_t *line, uint16_t y, uint8_t c) {
    switch (type) {
        case DRAW_FONT:
        case DRAW_BUFFERED_1BPP:
        case DRAW_MASK:
            if (c != color) return;
            if ((y >= ypos) && (y < height + ypos)) {  // was y > ypos, not >=
                // the item's row: the last one first when mirrored (height - 1: row "height" is past the bitmap)
                uint8_t *row = &buffer[(mirrorH ? height - 1 - (y - ypos) : y - ypos) * widthBytes];
                static uint8_t mirrored[256];  // widthBytes is a uint8_t; reversed here, not in the bitmap itself
                if (mirrorV) {                 // (a driver may render a line twice: dualucbwry, partial redraws)
                    memcpy(mirrored, row, widthBytes);
                    reverseBytes(mirrored, widthBytes);
                    row = mirrored;
                }
                copyWithByteShift(line, row, drawnWidthBytes, xpos / 8);
            }
            break;
        case DRAW_COMPRESSED:
            if ((color < 2) && (c != color)) return;
            if (color == 2) {
                // decompress 2bpp
                if ((y >= ypos) && (y < height + ypos)) {
                    uint32_t offset = this->imageHeaderOffset;

                    // get the offset for the second bitplane
                    uint32_t offset_r = offset + (1 * height * widthBytes);

                    decompress **decomp = (decompress **)this->buffer;
                    uint8_t *dbuffer_b = (uint8_t *)malloc(widthBytes);
                    uint8_t *dbuffer_r = (uint8_t *)malloc(widthBytes);

                    // Read the requested line of B/W from the first frame
                    // Read the requested line of R/Y from the second frame
                    if (mirrorH) {
                        decomp[0]->getBlock(offset + (height - 1 - (y - ypos)) * widthBytes, dbuffer_b, widthBytes);
                        decomp[1]->getBlock(offset_r + (height - 1 - (y - ypos)) * widthBytes, dbuffer_r, widthBytes);
                    } else {
                        decomp[0]->getBlock(offset + (y - ypos) * widthBytes, dbuffer_b, widthBytes);
                        decomp[1]->getBlock(offset_r + (y - ypos) * widthBytes, dbuffer_r, widthBytes);
                    }

                    // Do bitwise operations to get different color planes
                    // color table:
                    //   | color  | BW | RY |
                    //   | white  | 0  | 0  |
                    //   | black  | 1  | 0  |
                    //   | red    | 0  | 1  |
                    //   | yellow | 1  | 1  |
                    switch (c) {
                        case COLOR_BLACK:
                            invert_bytes(dbuffer_r, widthBytes);
                            and_array(dbuffer_b, dbuffer_r, widthBytes);
                            break;
                        case COLOR_RED:
                            invert_bytes(dbuffer_b, widthBytes);
                            and_array(dbuffer_b, dbuffer_r, widthBytes);
                            break;
                        case COLOR_YELLOW:
                            and_array(dbuffer_b, dbuffer_r, widthBytes);
                            break;
                    }

                    if (mirrorV) {
                        reverseBytes(dbuffer_b, widthBytes);
                    }

                    copyWithByteShift(line, dbuffer_b, drawnWidthBytes, xpos / 8);
                    free(dbuffer_b);
                    free(dbuffer_r);
                }
            } else {
                // 1bpp (black/white)
                if ((y >= ypos) && (y < height + ypos)) {
                    uint32_t offset = this->imageHeaderOffset;
                    decompress **decomp = (decompress **)this->buffer;
                    uint8_t *dbuffer_b = (uint8_t *)malloc(widthBytes);

                    if (mirrorH) {
                        decomp[0]->getBlock(offset + (height - 1 - (y - ypos)) * widthBytes, dbuffer_b, widthBytes);
                    } else {
                        decomp[0]->getBlock(offset + (y - ypos) * widthBytes, dbuffer_b, widthBytes);
                    }

                    if (mirrorV) {
                        reverseBytes(dbuffer_b, widthBytes);
                    }
                    copyWithByteShift(line, dbuffer_b, drawnWidthBytes, xpos / 8);
                    free(dbuffer_b);
                }
            }
            break;
        case DRAW_EEPROM_1BPP:
            if (c != color) return;
            if (mirrorH)
                y = effectiveYRes - 1 - y;
            if (mirrorV) {
                uint8_t *dbuffer = (uint8_t *)malloc(widthBytes);
                HAL_flashRead((uint32_t)buffer + (y * (effectiveXRes / 8)), dbuffer, (effectiveXRes / 8));
                reverseBytes(dbuffer, widthBytes);
                memcpy(line, dbuffer, widthBytes);
                free(dbuffer);
            } else {
                HAL_flashRead((uint32_t)buffer + (y * (effectiveXRes / 8)), line, (effectiveXRes / 8));
            }
            break;
        case DRAW_EEPROM_2BPP:
            if (mirrorH) {
                y = effectiveYRes - 1 - y;
            }
            {
                // Inline declaration of variables in a case statement can only happen inside a block
                uint8_t *dbuffer_r = (uint8_t *)malloc(widthBytes);
                uint8_t *dbuffer_b = (uint8_t *)malloc(widthBytes);
                // Read the requested line of B/W from the first frame
                HAL_flashRead((uint32_t)(buffer + ((y + (0 * effectiveYRes)) * (effectiveXRes / 8))), dbuffer_b, (effectiveXRes / 8));
                // Read the requested line of R/Y from the second frame
                HAL_flashRead((uint32_t)(buffer + ((y + (1 * effectiveYRes)) * (effectiveXRes / 8))), dbuffer_r, (effectiveXRes / 8));
                switch (c) {
                    // color table:
                    //   | color  | BW | RY |
                    //   | white  | 0  | 0  |
                    //   | black  | 1  | 0  |
                    //   | red    | 0  | 1  |
                    //   | yellow | 1  | 1  |
                    case 0:
                        invert_bytes(dbuffer_r, widthBytes);
                        and_array(dbuffer_b, dbuffer_r, widthBytes);
                        break;
                    case 1:
                        invert_bytes(dbuffer_b, widthBytes);
                        and_array(dbuffer_b, dbuffer_r, widthBytes);
                        break;
                    case 2:
                        and_array(dbuffer_b, dbuffer_r, widthBytes);
                        break;
                }
                if (mirrorV) {
                    reverseBytes(dbuffer_b, widthBytes);
                }
                copyWithByteShift(line, dbuffer_b, drawnWidthBytes, xpos / 8);
                free(dbuffer_b);
                free(dbuffer_r);
            }   
            break;
        default:
            printf("DRAW: Not supported mode!\n");
            break;
    }
}

// One column of a RAM bitmap into a line of the display (items drawn across the display's lines): a pointer walks
// down the column and a mask along the line, instead of an address and a bit computed for every pixel. Clipped to
// the line (lineLen pixels): an item that sticks out past an edge doesn't write outside it.
static void columnToLine(const uint8_t *buffer, uint16_t width, uint16_t height, uint16_t widthBytes, uint16_t x,
                         int16_t ypos, bool mirrorH, bool mirrorV, bool clear, uint8_t *line, int32_t lineLen) {
    uint16_t col = mirrorV ? width - 1 - x : x;
    int32_t first = ypos < 0 ? -ypos : 0, last = height;
    if (ypos + last > lineLen) last = lineLen - ypos;
    if (last <= first) return;
    const uint8_t bit = 0x80 >> (col & 7);
    const int32_t step = mirrorH ? widthBytes : -(int32_t)widthBytes;
    const uint8_t *p = buffer + (col >> 3) + (mirrorH ? 0 : (uint32_t)(height - 1) * widthBytes) + first * step;
    int32_t pos = ypos + first;
    uint8_t *o = line + (pos >> 3), om = 0x80 >> (pos & 7);
    for (int32_t n = last - first; n; n--, p += step) {
        if (*p & bit) {
            if (clear)
                *o &= ~om;
            else
                *o |= om;
        }
        if (!(om >>= 1)) om = 0x80, o++;
    }
}

void drawItem::getYLine(uint8_t *line, uint16_t x, uint8_t c) {
    switch (type) {
        case DRAW_FONT:
        case DRAW_BUFFERED_1BPP:
        case DRAW_MASK:
            if (c != color) return;
            if ((x >= xpos) && (x < width + xpos))
                columnToLine(buffer, width, height, widthBytes, x - xpos, ypos, mirrorH, mirrorV, type == DRAW_MASK, line,
                             effectiveXRes);
            break;
        case DRAW_COMPRESSED:
            // this is incredibly slow, and very naive. Just don't. Maybe if you want to test if everything works. It'll decompress about 50% of the file *PER PIXEL*. Good for load testing
            if ((color < 2) && (c != color)) return;
            if ((x >= xpos) && (x < width + xpos)) {
                uint32_t offset = this->imageHeaderOffset;
                offset += c * height * widthBytes;
                // plane 0 or 1 as stored; pixels with both bits set are in both, there is no separate third layer here
                if (c > 1) return;
                decompress *decomp = ((decompress **)this->buffer)[0];
                x -= xpos;
                for (uint16_t curY = 0; curY < height; curY++) {
                    uint16_t curYMirrored = curY;
                    if (!mirrorH) curYMirrored = height - 1 - curY;
                    if (mirrorV) {
                        if (decomp->readByte(offset + ((width - 1 - x) / 8) + (curYMirrored * widthBytes)) & (1 << (7 - ((width - 1 - x) % 8)))) {
                            line[(curY + ypos) / 8] |= (1 << (7 - ((curY + ypos) % 8)));
                        }
                    } else {
                        if (decomp->readByte(offset + (x / 8) + (curYMirrored * widthBytes)) & (1 << (7 - (x % 8)))) {
                            line[(curY + ypos) / 8] |= (1 << (7 - ((curY + ypos) % 8)));
                        }
                    }
                }
            }
            break;

        default:
            break;
    }
}

void drawItem::getDrawLine(uint8_t *line, uint16_t number, uint8_t c) {
    if (direction) {
        getYLine(line, number, c);
    } else {
        getXLine(line, number, c);
    }
}

void drawItem::addItem(uint8_t *data, uint16_t w, uint16_t h) {
    width = w;
    height = h;
    widthBytes = w / 8;
    if (w % 8) widthBytes++;
    buffer = data;
}

bool drawItem::addToList() {
    for (uint8_t i = 0; i < DRAWITEM_LIST_SIZE; i++) {
        if (drawItems[i] == nullptr) {
            drawItems[i] = this;
            return true;
        };
    }
    // The list is full. Every caller lets go of the item here: free it (and its buffer), else it leaks until
    // a restart (a screen with too many items left the tag without memory for an image transfer)
    printf("draw: list full, item dropped\n");
    delete this;
    return false;
}

void drawItem::checkBounds() {
    drawnWidthBytes = widthBytes;

    // if(!direction){ // draw X lines
    // (an int: past the line's end the uint8_t wrapped, and the whole row was copied past the line buffer)
    int availBytesWidth = (int)(effectiveXRes / 8) - xpos / 8;
    if (xpos < 0 || availBytesWidth < 0) availBytesWidth = 0;
    if (widthBytes < availBytesWidth) availBytesWidth = widthBytes;
    drawnWidthBytes = availBytesWidth;
}

drawItem::~drawItem() {
    if (cleanUp) {
        switch (this->type) {
            case drawItem::drawType::DRAW_COMPRESSED: {
                decompress **dec = (decompress **)this->buffer;
                if (!dec) break;  // the stream didn't open: deleted before it had any
                if (dec[0]) delete dec[0];
                if (dec[1]) delete dec[1];
                free(dec);
            } break;
            default:
                free(buffer);
                break;
        }
    }
}

drawItem::drawItem() {
    if (drawDirectionRight) {
        direction = true;
        mirrorH = true;
    }
}

void drawItem::setRotation(enum rotation ro) {
    if (drawDirectionRight) {
        direction = true;
        mirrorH = true;
    }

    switch (ro) {
        case ROTATE_0:
            break;
        case ROTATE_270:
            direction = !direction;
            mirrorH = !mirrorH;
            mirrorV = !mirrorV;
            break;
        case ROTATE_180:
            mirrorH = !mirrorH;
            mirrorV = !mirrorV;
            break;
        case ROTATE_90:
            direction = !direction;
            break;
    };
}

void fontrender::drawFastHLine(uint16_t x, uint16_t y, uint16_t w) {
    while (w--) {
        fb[(x / 8) + (y * bufferByteWidth)] |= (uint8_t)(1 << (7 - ((uint8_t)x % 8)));
        x++;
    }
}

void fontrender::fillRect(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    for (uint16_t curY = y; curY < y + h; curY++) {
        drawFastHLine(x, curY, w);
    }
}

// 'regular' font rendering functions
uint8_t fontrender::getCharWidth(uint16_t c) {
    if ((c >= gfxFont->first) && (c <= gfxFont->last)) {
        c -= gfxFont->first;
        GFXglyph *glyph = &(gfxFont->glyph[c]);
        return glyph->xAdvance;
    }
    return 0;
}

fontrender::fontrender(const GFXfont *font) {
    gfxFont = (GFXfont *)font;
}

void fontrender::setFont(const GFXfont *font) {
    gfxFont = (GFXfont *)font;
}

uint8_t fontrender::drawChar(int32_t x, int32_t y, uint16_t c, uint8_t size) {
    // Filter out bad characters not present in font
    if ((c >= gfxFont->first) && (c <= gfxFont->last)) {
        c -= gfxFont->first;
        GFXglyph *glyph = &(gfxFont->glyph[c]);
        uint8_t *bitmap = (uint8_t *)gfxFont->bitmap;
        uint32_t bo = glyph->bitmapOffset;
        uint8_t w = glyph->width,
                h = glyph->height;
        int8_t xo = glyph->xOffset,
               yo = glyph->yOffset;

        uint8_t xx, yy, bits = 0, bit = 0;
        int16_t xo16 = 0, yo16 = 0;

        if (size > 1) {
            xo16 = xo;
            yo16 = yo;
        }

        // GFXFF rendering speed up
        uint16_t hpc = 0;  // Horizontal foreground pixel count
        for (yy = 0; yy < h; yy++) {
            for (xx = 0; xx < w; xx++) {
                if (bit == 0) {
                    bits = bitmap[bo++];
                    bit = 0x80;
                }
                if (bits & bit)
                    hpc++;
                else {
                    if (hpc) {
                        if (size == 1)
                            drawFastHLine(x + xo + xx - hpc, y + yo + yy, hpc);
                        else
                            fillRect(x + (xo16 + xx - hpc) * size, y + (yo16 + yy) * size, size * hpc, size);
                        hpc = 0;
                    }
                }
                bit >>= 1;
            }
            // Draw pixels for this line as we are about to increment yy
            if (hpc) {
                if (size == 1)
                    drawFastHLine(x + xo + xx - hpc, y + yo + yy, hpc);
                else
                    fillRect(x + (xo16 + xx - hpc) * size, y + (yo16 + yy) * size, size * hpc, size);
                hpc = 0;
            }
        }
        return glyph->xAdvance;
    }
    return 0;
}

void fontrender::epdPrintf(uint16_t x, uint16_t y, uint8_t color, enum rotation ro, const char *c, ...) {
    drawItem *di = new drawItem;
    if (di == nullptr) return;
    di->setRotation(ro);

    // prepare a drawItem, exchange x/y if necessary.
    if (di->direction ^ drawDirectionRight) {
        int16_t temp = x;
        x = y;
        y = temp;
    }

    // output string using vsnprintf
    char out_buffer[256];
    va_list lst;
    va_start(lst, c);
    uint8_t len = vsnprintf(out_buffer, 255, c, lst);
    va_end(lst);

    // account for offset in font rendering
    if (!di->direction) {
        Xpixels = x % 8;  // total drawing width increased by x%8
    } else {
        Xpixels = 0;
    }

    // find out the total length of the string
    for (uint8_t c = 0; c < len; c++) {
        Xpixels += (uint16_t)getCharWidth(out_buffer[c]);
    }

    // find out the high and low points for given font
    int8_t high = 0;
    int8_t low = 0;
    for (uint8_t curchar = 0; curchar < len; curchar++) {
        uint8_t c = out_buffer[curchar];

        if ((c >= gfxFont->first) && (c <= gfxFont->last)) {
            c -= gfxFont->first;
            int8_t glyphUL = gfxFont->glyph[c].yOffset;
            if (glyphUL < high) high = glyphUL;
            int8_t glyphHeight = gfxFont->glyph[c].height;

            if ((glyphUL + glyphHeight) > low) low = glyphUL + glyphHeight;
        }
    }
    // Actual font height (reduces memory footprint)
    int8_t height = -1 * (high - low) + 1;

    // determine actual width
    bufferByteWidth = Xpixels / 8;
    if (Xpixels % 8) bufferByteWidth++;

    // allocate framebuffer
    fb = (uint8_t *)calloc(bufferByteWidth * height, 1);

    if (!fb) {
        printf("DRAW: Tried to allocate a buffer %d x %d\n and failed...", bufferByteWidth, height);
        delete di;
        return;
    }

    uint16_t curX;
    if (!di->direction) {
        curX = x % 8;  // start drawing at x%8s
    } else {
        curX = 0;
    }
    for (uint8_t c = 0; c < len; c++) {
        curX += (uint16_t)drawChar(curX, height - low, out_buffer[c], 1);
    }

    di->addItem(fb, curX, height);
    di->ypos = y;
    di->xpos = x;
    di->color = color;
    di->type = drawItem::drawType::DRAW_FONT;
    di->checkBounds();
    di->addToList();
}
