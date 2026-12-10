#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

struct BinFont;
struct Device;
struct PixelBuffer;
struct Thread;

namespace tt::app::boot {

/** A PNG image in memory */
struct BootLogo {
    const uint8_t* data = nullptr;
    size_t size = 0;
};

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
    /** Monospace font, loaded on the first show() with text */
    BinFont* textFont = nullptr;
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
     * @param[in] logo a PNG image
     * @return false when the logo couldn't be decoded, which shows nothing
     */
    bool startLogoRipple(const BootLogo& logo);

    /**
     * Shows a logo with text lines below it, centered on a black background.
     * @param[in] logo a PNG image, or empty for no logo
     * @param[in] lines text lines, wrapped when they're too long for the display
     * @return false when the logo couldn't be decoded, which shows no logo
     */
    bool show(const BootLogo& logo, const std::vector<std::string>& lines);

    /**
     * Shows a QR code with text lines below it, centered on a black background. The set modules are white.
     * @param[in] moduleCount the width and height of the QR code in modules
     * @param[in] isModuleSet whether the module at (x, y) is set
     * @param[in] lines text lines, wrapped when they're too long for the display
     */
    void showQrCode(int moduleCount, const std::function<bool(int x, int y)>& isModuleSet, const std::vector<std::string>& lines);
};

/**
 * @param[in] action what happens on input, e.g. "reboot"
 * @return "Press any key to <action>" when a keyboard is available, otherwise
 * "Touch the screen to <action>" when a pointer is available, otherwise an empty string
 */
std::string getInputPrompt(const std::string& action);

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
 * @param[in] logo a PNG image, or empty for no logo
 * @param[in] lines text lines above the options
 */
BootChoice waitForBootChoice(BootScreen& screen, const BootLogo& logo, const std::vector<std::string>& lines);

}
