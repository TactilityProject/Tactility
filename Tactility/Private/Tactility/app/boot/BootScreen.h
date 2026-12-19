#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct BinFont;
struct BinFontGlyph;
struct Device;
struct PixelBuffer;
struct Thread;

namespace tt::app::boot {

/** A decoded image, or an empty one for no image */
struct BootLogo {
    /** The pixels, 4 bytes each (red, green, blue and alpha) without padding */
    std::shared_ptr<uint8_t> rgba;
    unsigned width = 0;
    unsigned height = 0;
};

class BootScreen;

/**
 * Decodes a PNG image.
 * @return the image, or an empty one when it can't be decoded
 */
BootLogo decodePngLogo(const uint8_t* data, size_t size);

/**
 * Decodes a baseline JPEG image.
 * @return the image, or an empty one when it can't be decoded
 */
BootLogo decodeJpegLogo(const uint8_t* data, size_t size);

/**
 * Rasterizes an SVG image to fill a part of the display, at the same size in both orientations.
 * @param[in] areaDivisor the image fills about 1 / areaDivisor of the display area
 * @return the image, or an empty one when it can't be rasterized
 */
BootLogo rasterizeSvgLogo(const BootScreen& screen, const char* data, size_t size, int areaDivisor);

/**
 * Draws boot screens directly to the display, for use while LVGL isn't running.
 * Content is drawn in the orientation from the display settings.
 */
class BootScreen {

    Device* display = nullptr;
    int panelWidth = 0;
    int panelHeight = 0;
    /** 0, 1, 2 or 3 for a rotation of 0, 90, 180 or 270 degrees */
    int rotation = 0;
    PixelBuffer* target = nullptr;
    /** True when target is a hardware frame buffer, which can be on screen while drawing */
    bool targetIsFrameBuffer = false;
    /** Second hardware frame buffer, kept in sync with target */
    PixelBuffer* secondFrameBuffer = nullptr;
    int bandHeight = 0;
    /** Text font, loaded on the first show() with text */
    BinFont* textFont = nullptr;
    /** Font of the language pack, for the characters that the text font lacks. Loaded on the first show() with such text. */
    BinFont* languageFont = nullptr;
    bool languageFontLoaded = false;

    /** @return the font that has the glyph of @a codepoint, or nullptr */
    BinFont* findGlyph(uint32_t codepoint, struct BinFontGlyph& glyph) const;
    /** Where the content is placed in the free space: 0 is the left or top edge, 0.5 is centered, 1 is the right or bottom edge */
    float anchorX = 0.5f;
    float anchorY = 0.5f;
    /** Decoded logo of the running ripple animation */
    struct Ripple;
    Ripple* ripple = nullptr;
    Thread* rippleThread = nullptr;

    int logicalWidth() const { return (rotation % 2 == 0) ? panelWidth : panelHeight; }
    int logicalHeight() const { return (rotation % 2 == 0) ? panelHeight : panelWidth; }

    /** @return true when the image has a pixel at (x, y), with its colour as RGB565 */
    using ImagePixel = std::function<bool(int x, int y, uint16_t& color)>;

    static int32_t rippleMain(void* context);

    /** Stops the ripple animation, and waits for the pass to finish unless cancel is true */
    void stopRipple(bool cancel);

    /**
     * Draws an image with text lines below it, centered on a black background.
     * @param[in] keepContent draw over what is on a hardware frame buffer instead of clearing it first, which avoids flicker
     * when only pixels of the same image change. Content that was drawn earlier must be at the same position.
     * @param[in] syncSecondFrameBuffer copy the result to the second hardware frame buffer
     */
    void draw(int imageWidth, int imageHeight, const ImagePixel& imagePixel, const std::vector<std::string>& lines, bool keepContent = false, bool syncSecondFrameBuffer = true);

public:

    ~BootScreen();

    /** Sets where the content of the next show() calls is placed. The default is centered, 0.5 for both. */
    void setAnchor(float x, float y) { anchorX = x; anchorY = y; }

    /** @return false when there is no usable display */
    bool begin();

    /** Releases the display and the font, so LVGL can take over. */
    void end();

    /** @return the smallest logical display dimension, or 0 when there is no display */
    int getSmallestDimension() const;

    /** @return the display width in the current orientation, or 0 when there is no display */
    int getLogicalWidth() const { return logicalWidth(); }

    /** @return the display height in the current orientation, or 0 when there is no display */
    int getLogicalHeight() const { return logicalHeight(); }

    /**
     * Shows a logo that lights up with a ripple moving upwards, on a background thread.
     * Returns once the first frame is on the display.
     * The next show() or showQrCode() cancels it. end() waits for it to finish.
     * @param[in] logo the image
     * @return false when the logo is empty, which shows nothing
     */
    bool startLogoRipple(const BootLogo& logo);

    /**
     * Shows a logo with text lines below it, centered on a black background.
     * @param[in] logo the image, or empty for no logo
     * @param[in] lines text lines, wrapped when they're too long for the display
     */
    void show(const BootLogo& logo, const std::vector<std::string>& lines);

    /**
     * Shows a QR code with text lines below it, centered on a black background. The set modules are white.
     * @param[in] moduleCount the width and height of the QR code in modules
     * @param[in] isModuleSet whether the module at (x, y) is set
     * @param[in] lines text lines, wrapped when they're too long for the display
     */
    void showQrCode(int moduleCount, const std::function<bool(int x, int y)>& isModuleSet, const std::vector<std::string>& lines);
};

/**
 * Translates a text of the boot screen, like tr(). Mark the text with tr_noop() for the extraction tool.
 * @return the translation, or @a text when the boot screen can't show it because the font of the language pack isn't available
 */
const char* bootTr(const char* text);

/**
 * @param[in] keyPrompt the prompt when a keyboard is available, e.g. "Press any key to reboot"
 * @param[in] touchPrompt the prompt when only a touch screen is available, e.g. "Touch the screen to reboot"
 * @return the prompt for the available input, or an empty string without input
 */
std::string getInputPrompt(const char* keyPrompt, const char* touchPrompt);

/** Blocks until any key is pressed on a keyboard or the screen is touched. */
void waitForInput();

enum class BootChoice {
    Reboot,
    PowerOff
};

/**
 * Shows the screen with the options "Reboot" and "Power off" below the lines, and blocks until one is confirmed.
 * Keyboards and encoders move the selection with the arrow keys, tab or the wheel, and confirm with enter.
 * A touch screen moves the selection with a tap and confirms with a long press.
 * @param[in] logo the image, or empty for no logo
 * @param[in] lines text lines above the options
 */
BootChoice waitForBootChoice(BootScreen& screen, const BootLogo& logo, const std::vector<std::string>& lines);

/**
 * Shows the screen with options below the lines, and blocks until one is confirmed. The input works like that of
 * waitForBootChoice().
 * @param[in] logo the image, or empty for no logo
 * @param[in] lines text lines above the options
 * @param[in] options labels of at most 9 characters
 * @param[in] initial the index of the option that is selected first
 * @return the index of the confirmed option
 */
size_t waitForChoice(BootScreen& screen, const BootLogo& logo, const std::vector<std::string>& lines, const std::vector<const char*>& options, size_t initial);

/** Notices a key press, or a touch that is held, while the boot runs */
class BootInputWatch {
    struct Subscriptions;
    Subscriptions* subscriptions = nullptr;
    size_t startTime = 0;

public:

    ~BootInputWatch();

    /** Starts watching the keyboards and the touch screen that are ready */
    void start();

    /**
     * Stops watching, after waiting until at least @a minimumMs passed since start(), unless input was seen earlier.
     * @return true when a key was pressed or the screen was touched since start()
     */
    bool stop(size_t minimumMs);
};

}
