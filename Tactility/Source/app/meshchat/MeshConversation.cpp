
#define L10N_APP "mesh"
#include <Tactility/i18n/AppDomain.h>
#include <Tactility/app/dialog/Dialog.h>
#include <Tactility/app/meshchat/MeshChatCommon.h>
#include <Tactility/app/qrcode/QrCode.h>

#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/system_bars.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/std/deque.hpp>
#include <tactility/std/map.hpp>
#include <tactility/std/vector.hpp>

#include <mesh/mesh.h>
#include <location/location.h>

#include <tactility/check.h>
#include <tactility/concurrent/task_event_group.h>
#include <tactility/log.h>

#include <lvgl/fonts.h>
#include <lvgl/icons/shared.h>
#include <lvgl/lvgl.h>
#include <lvgl/theme.h>
#include <lvgl/widgets/text_button.h>
#include <lvgl/widgets/toolbar.h>

#include <cstring>
#include <ctime>
#include <string>
#include <localisation/tr.h>

namespace tt::app::meshchat {

extern const ::AppManifest conversationManifest;

namespace {

/** Fits the URIs of channels, e.g. a Meshtastic URL with a 32-byte key */
constexpr size_t CHANNEL_URI_SIZE = 256;

constexpr auto* TAG = "MeshConversation";
/** The messages that are loaded at once: the newest ones when the conversation opens, and older ones on request */
constexpr size_t PAGE_SIZE = 50;

/** The counts of a message that is retried or repeated. They are only known while this app listens. */
struct DeliveryDetail {
    uint8_t retryAttempt = 0;
    uint8_t retryMax = 0;
    uint8_t repeats = 0;
};

struct Context {
    uint32_t appInstanceId;
    WindowId window = 0;
    TaskEventGroup* eventGroup = nullptr;
    uint32_t menuBit = 0;
    uint32_t loadOlderBit = 0;
    /** Signaled by a location's "Show on map" button, which stored the location in mapLatitude and mapLongitude first */
    uint32_t mapBit = 0;
    double mapLatitude = 0.0;
    double mapLongitude = 0.0;
    /** Whether Maps is installed, which shows the locations in messages. Read when the conversation opens. */
    bool mapsInstalled = false;
    /** Signaled by a selection dialog, which stores what it was for in selectKind, and the selected index in selectResult, first */
    uint32_t selectResultBit = 0;
    enum class SelectKind { Menu, Notifications } selectKind = SelectKind::Menu;
    int32_t selectResult = WINDOW_DIALOG_DISMISSED;
    /** The action of each option of the open menu */
    tt::std::vector<int> menuItems;
    /** Signaled by a confirmation dialog, which stores what it was for in confirmKind, and the pressed button in confirmResult, first */
    uint32_t confirmBit = 0;
    enum class Confirm { Remove, DeleteHistory } confirmKind = Confirm::Remove;
    int32_t confirmResult = WINDOW_DIALOG_DISMISSED;
    bool isContact = true;
    /** A channel with a key that isn't derived from its name, so it has to be shared */
    bool isPrivateChannel = false;
    /** The mesh network can share the channel with other apps, as a URI */
    MeshAddress peer {};
    uint8_t channel = 0;
    /** The mesh network of the conversation. The peer and channel mean something else in another one. */
    ::std::string backend;
    ::std::string title;
    /** Oldest first */
    tt::std::deque<MeshMessage> messages;
    /** The most messages that are kept, which grows with every page of older messages */
    size_t messageLimit = PAGE_SIZE;
    /** Whether the conversation has messages that are older than the ones that are loaded */
    bool hasOlder = false;
    /** By seq of the message. Changed with the LVGL lock held, as the widgets are rebuilt from it. */
    tt::std::map<uint32_t, DeliveryDetail> details;
    // Valid while the window is shown
    lv_obj_t* statusLabel = nullptr;
    lv_obj_t* list = nullptr;
    /** The first child of the list while there are older messages */
    lv_obj_t* loadOlderButton = nullptr;
    lv_obj_t* input = nullptr;
    /**
     * Keys and the rotary encoder treat the history as one widget, so they don't step through every message to reach
     * the input. Pressing it enters it: the group is then in editing mode, and the steps select its messages and
     * buttons (this one) until they leave it at either end.
     */
    lv_obj_t* selected = nullptr;
};

const MeshAddress* getPeer(const Context* ctx) {
    return ctx->isContact ? &ctx->peer : nullptr;
}

/** How far a message got. Channel messages are never acknowledged by their recipients. */
::std::string getReceiptText(MeshDeliveryState delivery, const DeliveryDetail& detail = {}) {
    switch (delivery) {
        case MESH_DELIVERY_QUEUED:
            return tr("Sending...");
        case MESH_DELIVERY_BLOCKED:
            return tr("Waiting");
        case MESH_DELIVERY_SENT:
            return tr("Sent");
        case MESH_DELIVERY_RETRYING:
            return detail.retryMax == 0 ? ::std::string(tr("Retrying...")) : i18n::format(tr("Retrying {}/{}..."), { ::std::to_string(detail.retryAttempt), ::std::to_string(detail.retryMax) });
        case MESH_DELIVERY_REPEATED:
            if (detail.repeats == 0) {
                return tr("Heard repeats");
            }
            return detail.repeats == 1 ? ::std::string(tr("Heard 1 repeat")) : i18n::format(tr("Heard {} repeats"), { ::std::to_string(detail.repeats) });
        case MESH_DELIVERY_DELIVERED:
            return ::std::string(LV_SYMBOL_OK " ") + tr("Delivered");
        case MESH_DELIVERY_FAILED:
            return ::std::string(LV_SYMBOL_CLOSE " ") + tr("Not delivered");
        case MESH_DELIVERY_CANCELLED:
            return tr("Cancelled");
        default:
            return "";
    }
}

/** Requires the LVGL lock */
::std::string getStatusText(const Context* ctx, const MeshMessage& message) {
    const auto detail = ctx->details.find(message.seq);
    return getReceiptText(message.delivery, detail != ctx->details.end() ? detail->second : DeliveryDetail {});
}

::std::string getMetaText(const MeshMessage& message) {
    ::std::string meta;
    if (message.wall_time > 0) {
        const time_t time = (time_t)message.wall_time;
        struct tm local {};
        char text[8];
        if (localtime_r(&time, &local) != nullptr && strftime(text, sizeof(text), "%H:%M", &local) > 0) {
            meta = text;
        }
    }
    return meta;
}

/** Same name, same colour. The shade follows the theme so the theme's text stays readable on top of it. */
lv_color_t getSenderColor(lv_obj_t* obj, const MeshMessage& message) {
    if (message.outgoing) {
        return lv_theme_get_color_secondary(obj);
    }
    uint32_t hash = 2166136261u;
    for (const char* c = message.sender_name; *c != '\0'; c++) {
        hash = (hash ^ static_cast<uint8_t>(*c)) * 16777619u;
    }
    // Mixes the bits, as the hash of similar names differs little in its low bits. The saturation and value vary too, so
    // names that end up with a similar hue still get different colours.
    hash ^= hash >> 16;
    hash *= 0x85ebca6bu;
    hash ^= hash >> 13;
    hash *= 0xc2b2ae35u;
    hash ^= hash >> 16;
    const auto color = lv_color_hsv_to_rgb(hash % 360, 55 + ((hash >> 9) % 3) * 20, 60 + ((hash >> 13) % 3) * 15);
    const bool darkTheme = lv_color_luminance(lv_obj_get_style_text_color(obj, LV_PART_MAIN)) > 127;
    return darkTheme ? lv_color_darken(color, LV_OPA_40) : lv_color_lighten(color, LV_OPA_50);
}

::std::string getActiveBackend() {
    char backend[MESH_BACKEND_ID_MAX_LENGTH + 1];
    return mesh_get_backend(backend, sizeof(backend)) == ERROR_NONE ? backend : "";
}

bool belongsToConversation(const Context* ctx, const MeshMessage& message) {
    if (ctx->backend != message.backend) {
        return false;
    }
    if (ctx->isContact) {
        return message.peer.length == ctx->peer.length && memcmp(message.peer.bytes, ctx->peer.bytes, ctx->peer.length) == 0;
    }
    return message.peer.length == 0 && message.channel == ctx->channel;
}

/** The theme's text colour, dimmed towards the background */
lv_color_t getMutedTextColor(lv_obj_t* obj) {
    const auto color = lv_obj_get_style_text_color(obj, LV_PART_MAIN);
    return lv_color_luminance(color) > 127 ? lv_color_darken(color, LV_OPA_40) : lv_color_lighten(color, LV_OPA_40);
}

/** The monochrome theme has no colours to tell senders apart, so the bar contrasts fully with the background */
lv_color_t getBarColor(lv_obj_t* obj, const MeshMessage& message, lv_color_t senderColor) {
    if (lvgl_theme_is_mono()) {
        return lv_obj_get_style_text_color(obj, LV_PART_MAIN);
    }
    if (message.outgoing && message.delivery == MESH_DELIVERY_FAILED) {
        LvglThemeSettings theme {};
        lvgl_theme_get_settings(&theme);
        return theme.color_error;
    }
    return senderColor;
}

/** The history's buttons are selected through the history (see Context::selected), so they aren't in the focus group */
void keepOutOfGroup(lv_obj_t* obj) {
    if (lv_obj_get_group(obj) != nullptr) {
        lv_group_remove_obj(obj);
    }
}

void onShowOnMapPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    const auto seq = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(lv_event_get_current_target_obj(event))));
    for (const auto& message : ctx->messages) {
        ChatLocation location;
        if (message.seq == seq && findChatLocation(message.text, location)) {
            ctx->mapLatitude = location.latitude;
            ctx->mapLongitude = location.longitude;
            // Starting an app is done by the app's own thread
            task_event_group_signal(ctx->eventGroup, ctx->mapBit);
            return;
        }
    }
}

/** Requires the LVGL lock. Messages of the user are right-aligned. */
lv_obj_t* createMessageItem(Context* ctx, const MeshMessage& message) {
    const bool right = message.outgoing;
    const auto color = getSenderColor(ctx->list, message);

    auto* item = lv_obj_create(ctx->list);
    lv_obj_set_size(item, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_hor(item, LV_DPX(4), LV_STATE_DEFAULT);
    lv_obj_set_style_pad_ver(item, LV_DPX(2), LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(item, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(item, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(item, false);
    lv_obj_set_user_data(item, reinterpret_cast<void*>(static_cast<uintptr_t>(message.seq)));
    // Shown when the message is selected in the history (see Context::selected)
    lv_obj_set_style_outline_color(item, lv_theme_get_color_primary(item), LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_width(item, LV_DPX(2), LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_pad(item, -LV_DPX(1), LV_STATE_FOCUS_KEY);
    const auto align = right ? LV_TEXT_ALIGN_RIGHT : LV_TEXT_ALIGN_LEFT;

    // The bar is the content's border on the side of the alignment
    auto* content = lv_obj_create(item);
    lv_obj_remove_style_all(content);
    lv_obj_set_size(content, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(content, LV_FLEX_FLOW_COLUMN);
    // The full-width labels aren't moved by this, only the "Show on map" button
    lv_obj_set_flex_align(content, LV_FLEX_ALIGN_START, right ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);
    lv_obj_set_style_border_width(content, LV_DPX(3), LV_STATE_DEFAULT);
    lv_obj_set_style_border_color(content, getBarColor(ctx->list, message, color), LV_STATE_DEFAULT);
    lv_obj_set_style_border_opa(content, LV_OPA_COVER, LV_STATE_DEFAULT);
    lv_obj_set_style_border_side(content, right ? LV_BORDER_SIDE_RIGHT : LV_BORDER_SIDE_LEFT, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_left(content, right ? 0 : LV_DPX(6), LV_STATE_DEFAULT);
    lv_obj_set_style_pad_right(content, right ? LV_DPX(6) : 0, LV_STATE_DEFAULT);

    auto* header = lv_obj_create(content);
    lv_obj_remove_style_all(header);
    lv_obj_set_size(header, LV_PCT(100), LV_SIZE_CONTENT);
    // Reversed, the delivery state is left of the name
    lv_obj_set_flex_flow(header, right ? LV_FLEX_FLOW_ROW_REVERSE : LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(header, right ? LV_FLEX_ALIGN_END : LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(header, LV_DPX(6), LV_STATE_DEFAULT);

    auto* nameLabel = lv_label_create(header);
    const ::std::string name = message.outgoing ? tr("You") : (message.sender_name[0] != '\0' ? message.sender_name : "?");
    lv_label_set_text(nameLabel, name.c_str());
    lv_obj_set_style_text_font(nameLabel, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(nameLabel, color, LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(nameLabel, LV_OPA_COVER, LV_STATE_DEFAULT);
    // Black or white, whichever contrasts most with the background
    lv_obj_set_style_text_color(nameLabel, lv_color_luminance(color) > 140 ? lv_color_black() : lv_color_white(), LV_STATE_DEFAULT);
    lv_obj_set_style_radius(nameLabel, LV_DPX(6), LV_STATE_DEFAULT);
    lv_obj_set_style_pad_hor(nameLabel, LV_DPX(6), LV_STATE_DEFAULT);
    lv_obj_set_style_pad_ver(nameLabel, LV_DPX(1), LV_STATE_DEFAULT);

    // Time
    auto* metaLabel = lv_label_create(header);
    lv_label_set_text(metaLabel, getMetaText(message).c_str());
    lv_obj_set_style_text_font(metaLabel, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);

    auto* text = lv_label_create(content);
    lv_obj_set_width(text, LV_PCT(100));
    lv_obj_set_style_text_align(text, align, LV_STATE_DEFAULT);
    lv_label_set_long_mode(text, LV_LABEL_LONG_MODE_WRAP);
    ChatLocation location;
    const bool hasLocation = findChatLocation(message.text, location);
    if (hasLocation && location.isPin) {
        // A location pin shows its label above the coordinates, not its wire format
        const ::std::string coordinates = formatCoordinates(location.latitude, location.longitude);
        const ::std::string pin = location.label.empty() ? coordinates : location.label + "\n" + coordinates;
        lv_label_set_text(text, pin.c_str());
    } else {
        lv_label_set_text(text, message.text);
    }

    if (message.outgoing) {
        auto* status = lv_label_create(content);
        lv_obj_set_width(status, LV_PCT(100));
        lv_obj_set_style_text_align(status, align, LV_STATE_DEFAULT);
        lv_obj_set_style_text_font(status, lvgl_get_text_font(FONT_SIZE_SMALL), LV_STATE_DEFAULT);
        lv_obj_set_style_text_color(status, getMutedTextColor(status), LV_STATE_DEFAULT);
        lv_label_set_text(status, getStatusText(ctx, message).c_str());
    }
    // After the status, which onDelivery() finds as the content's third child
    if (hasLocation && ctx->mapsInstalled) {
        auto* button = lvgl_text_button_create(content);
        lv_obj_set_user_data(button, reinterpret_cast<void*>(static_cast<uintptr_t>(message.seq)));
        lv_obj_add_event_cb(button, onShowOnMapPressed, LV_EVENT_SHORT_CLICKED, ctx);
        keepOutOfGroup(button);
        lv_label_set_text(lv_label_create(button), tr("Show on map"));
    }
    return item;
}

/** Requires the LVGL lock */
void scrollToNewest(Context* ctx) {
    lv_obj_update_layout(ctx->list);
    lv_obj_scroll_to_y(ctx->list, LV_COORD_MAX, LV_ANIM_OFF);
}

void onLoadOlderPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    task_event_group_signal(ctx->eventGroup, ctx->loadOlderBit);
}

/** Requires the LVGL lock. The button is at the scroll limit of the list, above the oldest message. */
void createLoadOlderButton(Context* ctx) {
    ctx->loadOlderButton = lvgl_text_button_create(ctx->list);
    lv_obj_set_width(ctx->loadOlderButton, LV_PCT(100));
    lv_obj_add_event_cb(ctx->loadOlderButton, onLoadOlderPressed, LV_EVENT_SHORT_CLICKED, ctx);
    keepOutOfGroup(ctx->loadOlderButton);
    auto* label = lv_label_create(ctx->loadOlderButton);
    lv_label_set_text(label, tr("Load more"));
    lv_obj_center(label);
    lv_obj_move_to_index(ctx->loadOlderButton, 0);
}

/** Requires the LVGL lock */
void showMessages(Context* ctx) {
    lv_obj_clean(ctx->list);
    ctx->loadOlderButton = nullptr;
    if (ctx->hasOlder) {
        createLoadOlderButton(ctx);
    }
    for (const auto& message : ctx->messages) {
        createMessageItem(ctx, message);
    }
    scrollToNewest(ctx);
}

/** Requires the LVGL lock */
void updateStatus(Context* ctx) {
    const bool on = mesh_get_state() == MESH_STATE_ON;
    lv_label_set_text(ctx->statusLabel, i18n::format(tr("Mesh: {}"), { mesh_state_to_string(mesh_get_state()) }).c_str());
    lv_obj_set_hidden(ctx->statusLabel, on);
}

/** @return true when another network was selected since this conversation was opened */
bool isBackendReplaced(const Context* ctx) {
    // Empty while mesh is off and the user never selected a network
    const auto backend = getActiveBackend();
    return !backend.empty() && !ctx->backend.empty() && backend != ctx->backend;
}

error_t sendText(const Context* ctx, const char* text) {
    // The channel can exist on the other network too
    if (isBackendReplaced(ctx)) {
        return ERROR_NOT_FOUND;
    }
    return mesh_send_text(getPeer(ctx), ctx->channel, text, nullptr);
}

void onSendPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    const char* text = lv_textarea_get_text(ctx->input);
    if (text[0] == '\0') {
        return;
    }
    const error_t error = sendText(ctx, text);
    if (error == ERROR_NONE) {
        lv_textarea_set_text(ctx->input, "");
    } else {
        LOG_W(TAG, "Failed to send: %s", error_to_string(error));
        lv_label_set_text(ctx->statusLabel, error == ERROR_INVALID_STATE ? tr("Turn mesh on to send messages") : error_to_string(error));
        lv_obj_set_hidden(ctx->statusLabel, false);
    }
}

/** The text limit of the textarea counts characters, but a message is limited in bytes */
void onInputInsert(lv_event_t* event) {
    auto* input = static_cast<lv_obj_t*>(lv_event_get_target(event));
    const auto* inserted = static_cast<const char*>(lv_event_get_param(event));
    if (strlen(lv_textarea_get_text(input)) + strlen(inserted) > MESH_TEXT_MAX_LENGTH) {
        lv_textarea_set_insert_replace(input, "");
    }
}

void onEmojiPicked(const char* emoji, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    if (emoji == nullptr) {
        return;
    }
    lvgl_lock();
    if (ctx->input != nullptr) {
        lv_textarea_add_text(ctx->input, emoji);
        lv_group_focus_obj(ctx->input);
    }
    lvgl_unlock();
}

void onEmojiPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    const error_t error = window_manager_emoji_dialog(ctx->appInstanceId, onEmojiPicked, ctx);
    if (error != ERROR_NONE) {
        LOG_W(TAG, "Failed to show the emoji dialog: %s", error_to_string(error));
    }
}

void onMenuPressed(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    task_event_group_signal(ctx->eventGroup, ctx->menuBit);
}

/** Adds a toolbar action that shows a shared icon, which the text font doesn't have */
void addIconAction(lv_obj_t* toolbar, const char* icon, lv_event_cb_t callback, void* userData) {
    auto* button = lvgl_toolbar_add_text_button_action(toolbar, icon, callback, userData);
    lv_obj_set_style_text_font(button, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
}

/** Scrolls the history by most of its visible height, which is the page buttons' step */
void scrollHistory(void* userData, int32_t direction) {
    auto* ctx = static_cast<Context*>(userData);
    if (ctx->list == nullptr) {
        return;
    }
    const int32_t step = lv_obj_get_height(ctx->list) * 4 / 5;
    // A positive step moves the content down, which shows the older messages
    lv_obj_scroll_by_bounded(ctx->list, 0, direction * step, LV_ANIM_ON);
}

void onPreviousPage(void* userData) { scrollHistory(userData, 1); }
void onNextPage(void* userData) { scrollHistory(userData, -1); }

/** What can be selected in the history, top to bottom: the "Load more" button, each message and its buttons */
void collectSelectable(lv_obj_t* obj, tt::std::vector<lv_obj_t*>& out, bool isMessage) {
    const uint32_t count = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < count; i++) {
        auto* child = lv_obj_get_child(obj, static_cast<int32_t>(i));
        if (lv_obj_is_hidden(child)) {
            continue;
        }
        if (lv_obj_has_class(child, &lv_button_class)) {
            out.push_back(child);
        } else if (!isMessage) {
            // A message: selectable itself, then its buttons
            out.push_back(child);
            collectSelectable(child, out, true);
        } else {
            collectSelectable(child, out, true);
        }
    }
}

void onSelectedDeleted(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->selected = nullptr;
}

/** Requires the LVGL lock. Null clears the selection. */
void selectInHistory(Context* ctx, lv_obj_t* obj) {
    if (ctx->selected != nullptr) {
        lv_obj_remove_state(ctx->selected, LV_STATE_FOCUS_KEY);
        lv_obj_remove_event_cb_with_user_data(ctx->selected, onSelectedDeleted, ctx);
    }
    ctx->selected = obj;
    if (obj != nullptr) {
        lv_obj_add_state(obj, LV_STATE_FOCUS_KEY);
        lv_obj_add_event_cb(obj, onSelectedDeleted, LV_EVENT_DELETE, ctx);
        lv_obj_scroll_to_view_recursive(obj, LV_ANIM_ON);
    }
}

/** Requires the LVGL lock. Leaves the history: the focus goes to the widget before or after it. */
void leaveHistory(Context* ctx, int direction) {
    selectInHistory(ctx, nullptr);
    lv_group_t* group = lv_obj_get_group(ctx->list);
    if (group == nullptr) {
        return;
    }
    lv_group_set_editing(group, false);
    if (direction < 0) {
        lv_group_focus_prev(group);
    } else if (direction > 0) {
        lv_group_focus_next(group);
    }
}

/** A key or the encoder's press on the history enters it, at the newest message. Touch scrolls it instead. */
void onHistoryClicked(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    lv_indev_t* indev = lv_indev_active();
    if (indev == nullptr || lv_indev_get_type(indev) != LV_INDEV_TYPE_KEYPAD) {
        return;
    }
    lv_group_t* group = lv_obj_get_group(ctx->list);
    if (group == nullptr || lv_group_get_editing(group)) {
        return;   // the release of the key that pressed an item in the history
    }
    tt::std::vector<lv_obj_t*> selectable;
    collectSelectable(ctx->list, selectable, false);
    if (selectable.empty()) {
        return;
    }
    lv_group_set_editing(group, true);
    selectInHistory(ctx, selectable.back());
}

/** While the history is entered, the steps and arrow keys arrive here as LV_KEY_UP and LV_KEY_DOWN */
void onHistoryKey(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    lv_group_t* group = lv_obj_get_group(ctx->list);
    if (group == nullptr || !lv_group_get_editing(group)) {
        return;
    }
    const uint32_t key = lv_event_get_key(event);
    if (key == LV_KEY_ESC) {
        leaveHistory(ctx, 0);
        return;
    }
    if (key == LV_KEY_ENTER) {
        if (ctx->selected != nullptr && lv_obj_has_class(ctx->selected, &lv_button_class)) {
            lv_obj_send_event(ctx->selected, LV_EVENT_SHORT_CLICKED, nullptr);
        }
        return;
    }
    int direction = 0;
    if (key == LV_KEY_DOWN || key == LV_KEY_RIGHT) {
        direction = 1;
    } else if (key == LV_KEY_UP || key == LV_KEY_LEFT) {
        direction = -1;
    } else {
        return;
    }
    tt::std::vector<lv_obj_t*> selectable;
    collectSelectable(ctx->list, selectable, false);
    int index = -1;
    for (size_t i = 0; i < selectable.size(); i++) {
        if (selectable[i] == ctx->selected) {
            index = static_cast<int>(i);
            break;
        }
    }
    // A selection that was deleted (e.g. the oldest message when a new one came in) continues at the newest one
    const int next = index < 0 ? static_cast<int>(selectable.size()) - 1 : index + direction;
    if (next < 0 || next >= static_cast<int>(selectable.size())) {
        leaveHistory(ctx, direction);
    } else {
        selectInHistory(ctx, selectable[next]);
    }
}

/** Another widget took the focus, e.g. by touch: the history is left */
void onHistoryDefocused(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    selectInHistory(ctx, nullptr);
    if (lv_group_t* group = lv_obj_get_group(ctx->list)) {
        lv_group_set_editing(group, false);
    }
}

/** The emoji dialog and the events of the list while it's deleted check these */
void onWindowDeleted(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->selected = nullptr;
    ctx->statusLabel = nullptr;
    ctx->list = nullptr;
    ctx->loadOlderButton = nullptr;
    ctx->input = nullptr;
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    lv_obj_add_event_cb(parent, onWindowDeleted, LV_EVENT_DELETE, ctx);
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    auto* toolbar = window_manager_toolbar_create(parent, ctx->appInstanceId, ctx->title.c_str());
    addIconAction(toolbar, LVGL_ICON_SHARED_MORE_VERT, onMenuPressed, ctx);

    ctx->statusLabel = lv_label_create(parent);
    lv_obj_set_width(ctx->statusLabel, LV_PCT(100));
    lv_obj_set_style_pad_hor(ctx->statusLabel, LV_DPX(8), LV_STATE_DEFAULT);
    updateStatus(ctx);

    ctx->list = lv_obj_create(parent);
    lv_obj_set_width(ctx->list, LV_PCT(100));
    lv_obj_set_flex_grow(ctx->list, 1);
    lv_obj_set_flex_flow(ctx->list, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(ctx->list, LV_DPX(2), LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(ctx->list, 0, LV_STATE_DEFAULT);
    // One stop for keys and the encoder, between the toolbar and the input (see Context::selected)
    ctx->selected = nullptr;
    if (lv_group_t* group = lv_group_get_default()) {
        lv_group_add_obj(group, ctx->list);
    }
    lv_obj_add_event_cb(ctx->list, onHistoryClicked, LV_EVENT_CLICKED, ctx);
    lv_obj_add_event_cb(ctx->list, onHistoryKey, LV_EVENT_KEY, ctx);
    lv_obj_add_event_cb(ctx->list, onHistoryDefocused, LV_EVENT_DEFOCUSED, ctx);
    const lv_color_t ring = lv_theme_get_color_primary(ctx->list);
    lv_obj_set_style_outline_color(ctx->list, ring, LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_width(ctx->list, LV_DPX(2), LV_STATE_FOCUS_KEY);
    lv_obj_set_style_outline_pad(ctx->list, -LV_DPX(2), LV_STATE_FOCUS_KEY);
    showMessages(ctx);
    // The history scrolls with the page buttons, also without touch
    system_bars_set_page_button_callbacks(onPreviousPage, onNextPage, ctx);
    system_bars_set_page_buttons_visible(true);

    auto* inputBar = lv_obj_create(parent);
    lv_obj_set_size(inputBar, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(inputBar, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(inputBar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_all(inputBar, 0, LV_STATE_DEFAULT);
    lv_obj_set_style_pad_left(inputBar, LV_DPX(4), LV_STATE_DEFAULT);
    lv_obj_set_style_pad_column(inputBar, LV_DPX(4), LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(inputBar, 0, LV_STATE_DEFAULT);
    lv_obj_set_scrollable(inputBar, false);

    ctx->input = lv_textarea_create(inputBar);
    lv_obj_set_flex_grow(ctx->input, 1);
    lv_textarea_set_one_line(ctx->input, true);
    lv_textarea_set_max_length(ctx->input, MESH_TEXT_MAX_LENGTH);
    lv_textarea_set_placeholder_text(ctx->input, tr("Type a message..."));
    lv_obj_add_event_cb(ctx->input, onSendPressed, LV_EVENT_READY, ctx);
    lv_obj_add_event_cb(ctx->input, onInputInsert, LV_EVENT_INSERT, ctx);

    auto* emojiButton = lv_button_create(inputBar);
    lv_obj_add_event_cb(emojiButton, onEmojiPressed, LV_EVENT_CLICKED, ctx);
    auto* emojiLabel = lv_label_create(emojiButton);
    lv_obj_set_style_text_font(emojiLabel, lvgl_get_shared_icon_default_font(), LV_STATE_DEFAULT);
    lv_label_set_text(emojiLabel, LVGL_ICON_SHARED_MOOD);

    auto* sendButton = lv_button_create(inputBar);
    lv_obj_add_event_cb(sendButton, onSendPressed, LV_EVENT_CLICKED, ctx);
    lv_label_set_text(lv_label_create(sendButton), tr("Send"));
}

/**
 * Starts an update of the widgets, or builds them when they don't exist yet, which shows the current state.
 * @return true when the caller has to update the widgets and call window_manager_end()
 */
bool beginUpdate(Context* ctx) {
    WindowContent content {};
    if (!window_manager_begin(ctx->window, &content)) {
        return false;
    }
    if (content.is_new) {
        createWidgets(content.root, ctx);
        window_manager_end(ctx->window);
        return false;
    }
    return true;
}

/** Builds the widgets when the window is shown and has none yet */
void buildWindow(Context* ctx) {
    if (beginUpdate(ctx)) {
        window_manager_end(ctx->window);
    }
}

/**
 * Reads a page of the messages before @a beforeSeq, or of the newest messages for 0. Queries the service, so it's called without the LVGL lock.
 * @param[out] page the messages, newest first
 * @param[out] hasOlder whether there are messages before the page
 * @return false when the messages couldn't be read
 */
bool readPage(const Context* ctx, uint32_t beforeSeq, tt::std::vector<MeshMessage>& page, bool& hasOlder) {
    // One more than a page tells whether there are older messages
    page.resize(PAGE_SIZE + 1);
    size_t count = 0;
    if (mesh_conversation_get(getPeer(ctx), ctx->channel, beforeSeq, page.data(), page.size(), &count) != ERROR_NONE) {
        page.clear();
        return false;
    }
    hasOlder = count > PAGE_SIZE;
    page.resize(hasOlder ? PAGE_SIZE : count);
    return true;
}

/** Queries the service, so it's called without the LVGL lock */
void loadMessages(Context* ctx) {
    tt::std::vector<MeshMessage> page;
    bool hasOlder = false;
    if (!readPage(ctx, 0, page, hasOlder)) {
        return;
    }
    lvgl_lock();
    ctx->hasOlder = hasOlder;
    for (auto iterator = page.rbegin(); iterator != page.rend(); ++iterator) {
        ctx->messages.push_back(*iterator);
    }
    lvgl_unlock();
}

/** Adds the page of messages before the oldest one that is shown, and keeps the shown messages in place */
void loadOlderMessages(Context* ctx) {
    if (!ctx->hasOlder || ctx->messages.empty()) {
        return;
    }
    tt::std::vector<MeshMessage> page;
    bool hasOlder = false;
    if (!readPage(ctx, ctx->messages.front().seq, page, hasOlder)) {
        return;
    }
    lvgl_lock();
    ctx->hasOlder = hasOlder;
    ctx->messageLimit += page.size();
    for (const auto& message : page) {
        ctx->messages.push_front(message);
    }
    lvgl_unlock();
    if (beginUpdate(ctx)) {
        // The message that was the oldest one stays where it is on the screen
        auto* anchor = lv_obj_get_child(ctx->list, ctx->loadOlderButton != nullptr ? 1 : 0);
        lv_obj_update_layout(ctx->list);
        const int32_t anchorY = (anchor != nullptr) ? lv_obj_get_y(anchor) : 0;
        const int32_t scrollY = lv_obj_get_scroll_y(ctx->list);
        if (!hasOlder && ctx->loadOlderButton != nullptr) {
            lv_obj_delete(ctx->loadOlderButton);
            ctx->loadOlderButton = nullptr;
        }
        const int32_t firstIndex = ctx->loadOlderButton != nullptr ? 1 : 0;
        // The page is newest first, so every item goes above the previous one
        for (const auto& message : page) {
            lv_obj_move_to_index(createMessageItem(ctx, message), firstIndex);
        }
        if (anchor != nullptr) {
            lv_obj_update_layout(ctx->list);
            lv_obj_scroll_to_y(ctx->list, scrollY + lv_obj_get_y(anchor) - anchorY, LV_ANIM_OFF);
        }
        window_manager_end(ctx->window);
    }
}

void onMessage(Context* ctx, uint32_t seq) {
    for (const auto& known : ctx->messages) {
        if (known.seq == seq) {
            return;
        }
    }
    MeshMessage message;
    if (mesh_message_get(seq, &message) != ERROR_NONE || !belongsToConversation(ctx, message)) {
        return;
    }
    lvgl_lock();
    ctx->messages.push_back(message);
    lvgl_unlock();
    // It is shown right away, so it isn't unread
    if (!message.outgoing) {
        mesh_mark_read(getPeer(ctx), ctx->channel);
    }
    lvgl_lock();
    const bool trimmed = ctx->messages.size() > ctx->messageLimit;
    if (trimmed) {
        ctx->details.erase(ctx->messages.front().seq);
        ctx->messages.pop_front();
        ctx->hasOlder = true;
    }
    lvgl_unlock();
    if (beginUpdate(ctx)) {
        if (trimmed) {
            lv_obj_delete(lv_obj_get_child(ctx->list, ctx->loadOlderButton != nullptr ? 1 : 0));
            if (ctx->loadOlderButton == nullptr) {
                createLoadOlderButton(ctx);
            }
        }
        createMessageItem(ctx, message);
        scrollToNewest(ctx);
        window_manager_end(ctx->window);
    }
}

void onDelivery(Context* ctx, uint32_t seq, MeshDeliveryState delivery, uint8_t retryAttempt, uint8_t retryMax, uint8_t repeats) {
    for (auto& message : ctx->messages) {
        if (message.seq != seq) {
            continue;
        }
        message.delivery = delivery;
        lvgl_lock();
        if (delivery == MESH_DELIVERY_RETRYING || delivery == MESH_DELIVERY_REPEATED) {
            ctx->details[seq] = { .retryAttempt = retryAttempt, .retryMax = retryMax, .repeats = repeats };
        } else {
            ctx->details.erase(seq);
        }
        lvgl_unlock();
        if (beginUpdate(ctx)) {
            const uint32_t count = lv_obj_get_child_count(ctx->list);
            for (uint32_t i = 0; i < count; i++) {
                auto* item = lv_obj_get_child(ctx->list, (int32_t)i);
                if (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(lv_obj_get_user_data(item))) == seq) {
                    auto* content = lv_obj_get_child(item, 0);
                    lv_obj_set_style_border_color(content, getBarColor(ctx->list, message, getSenderColor(ctx->list, message)), LV_STATE_DEFAULT);
                    auto* header = lv_obj_get_child(content, 0);
                    lv_label_set_text(lv_obj_get_child(header, 1), getMetaText(message).c_str());
                    if (message.outgoing) {
                        lv_label_set_text(lv_obj_get_child(content, 2), getStatusText(ctx, message).c_str());
                    }
                    break;
                }
            }
            window_manager_end(ctx->window);
        }
        return;
    }
}

/** Looks up the channel. @return false when it isn't known */
bool getChannel(const Context* ctx, MeshChannel* channel) {
    MeshChannel channels[8];
    size_t count = 0;
    if (mesh_get_channels(channels, 8, &count) != ERROR_NONE) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (channels[i].index == ctx->channel) {
            *channel = channels[i];
            return true;
        }
    }
    return false;
}

void showChannelKey(Context* ctx) {
    MeshChannel channel;
    if (!getChannel(ctx, &channel) || channel.key_length == 0) {
        dialog::alert(ctx->appInstanceId, tr("Channel key"), tr("The key isn't available."));
        return;
    }
    MeshAddress key {};
    memcpy(key.bytes, channel.key, channel.key_length);
    key.length = channel.key_length;
    const ::std::string text = addressToHex(key);
    dialog::alert(ctx->appInstanceId, tr("Channel key"), text);
}

/** Gets the URI of the channel, or shows why there is none. @return false when there is none */
bool getChannelUri(Context* ctx, char* uri, size_t uriSize) {
    const error_t error = mesh_get_channel_uri(ctx->channel, uri, uriSize);
    if (error == ERROR_NONE) {
        return true;
    }
    ::std::string reason;
    if (error == ERROR_OUT_OF_RANGE) {
        reason = tr("Other apps only accept a channel name of up to 11 characters.");
    } else if (error == ERROR_INVALID_STATE) {
        reason = getNotReadyText();
    } else {
        reason = error_to_string(error);
    }
    dialog::alert(ctx->appInstanceId, tr("Couldn't share channel"), reason);
    return false;
}

/** Shows the channel as a QR code that other mesh apps scan to add it */
void showChannelQr(Context* ctx) {
    char uri[CHANNEL_URI_SIZE];
    if (getChannelUri(ctx, uri, sizeof(uri))) {
        qrcode::start(uri);
    }
}

void showChannelUrl(Context* ctx) {
    char uri[CHANNEL_URI_SIZE];
    if (getChannelUri(ctx, uri, sizeof(uri))) {
        dialog::alert(ctx->appInstanceId, tr("Channel URL"), uri);
    }
}

/** Shows a confirmation. Its result is handled by the app's task, as it removes things from the mesh. */
void startConfirmation(Context* ctx, Context::Confirm kind, const char* title, const char* message, const char* confirmLabel) {
    ctx->confirmKind = kind;
    dialog::alert(ctx->appInstanceId, title, message, { confirmLabel, tr("Cancel") }, [](int32_t button, void* userData) {
        auto* ctx = static_cast<Context*>(userData);
        ctx->confirmResult = button;
        task_event_group_signal(ctx->eventGroup, ctx->confirmBit);
    }, ctx);
}

void startRemoveDialog(Context* ctx) {
    const char* title = ctx->isContact ? tr("Remove contact") : tr("Leave channel");
    const char* message = ctx->isContact ? tr("The messages are kept.") : tr("The messages are kept, but new messages in this channel aren't received anymore.");
    startConfirmation(ctx, Context::Confirm::Remove, title, message, tr("Remove"));
}

void startDeleteHistoryDialog(Context* ctx) {
    startConfirmation(ctx, Context::Confirm::DeleteHistory, tr("Delete message history"), tr("All messages of this conversation are deleted."), tr("Delete"));
}

void onDeleteHistoryResult(Context* ctx, int32_t result) {
    if (result != 0) {
        return;
    }
    const error_t error = mesh_delete_conversation(getPeer(ctx), ctx->channel);
    if (error != ERROR_NONE) {
        LOG_E(TAG, "Failed to delete the history: %s", error_to_string(error));
        dialog::alert(ctx->appInstanceId, tr("Couldn't delete"), error == ERROR_INVALID_STATE ? tr("Turn mesh on to delete the messages.") : error_to_string(error));
        return;
    }
    lvgl_lock();
    ctx->messages.clear();
    ctx->details.clear();
    ctx->hasOlder = false;
    ctx->messageLimit = PAGE_SIZE;
    lvgl_unlock();
    if (beginUpdate(ctx)) {
        showMessages(ctx);
        window_manager_end(ctx->window);
    }
}

/** The order of these matches the options of the selection dialog, see startMenu() */
enum class MenuItem { ShareLocation, Details, ChannelKey, ChannelQr, ChannelUrl, Notifications, DeleteHistory, Remove };

/** Sends this device's location as a location pin (m:<lat>,<lon>|<name>|), which other clients show as a place */
void shareLocation(Context* ctx) {
    Location location {};
    if (!location_is_enabled() || location_get(&location) != ERROR_NONE) {
        dialog::alert(ctx->appInstanceId, tr("Share location"), tr("The location isn't known yet."));
        return;
    }
    char name[MESH_NAME_MAX_LENGTH + 1] = {};
    if (mesh_get_node_name(name, sizeof(name)) != ERROR_NONE) {
        name[0] = '\0';
    }
    const ::std::string pin = formatChatLocationPin(location.latitude, location.longitude, name);
    const error_t error = sendText(ctx, pin.substr(0, MESH_TEXT_MAX_LENGTH).c_str());
    if (error != ERROR_NONE) {
        dialog::alert(ctx->appInstanceId, tr("Couldn't send"), error == ERROR_INVALID_STATE ? tr("Turn mesh on to send messages") : error_to_string(error));
    }
}

void startSelection(Context* ctx, Context::SelectKind kind, const char* title, const ::std::vector<::std::string>& items) {
    ctx->selectKind = kind;
    dialog::selection(ctx->appInstanceId, title, items, [](int32_t selected, void* userData) {
        auto* ctx = static_cast<Context*>(userData);
        ctx->selectResult = selected;
        task_event_group_signal(ctx->eventGroup, ctx->selectResultBit);
    }, ctx);
}

/** Whether the channel's backend can share it. Asked each time, as it can't tell while mesh starts. */
bool canShareChannel(Context* ctx) {
    char uri[CHANNEL_URI_SIZE];
    const error_t result = mesh_get_channel_uri(ctx->channel, uri, sizeof(uri));
    return result == ERROR_NONE || result == ERROR_OUT_OF_RANGE;
}

void startMenu(Context* ctx) {
    ctx->menuItems.clear();
    ::std::vector<::std::string> items;
    if (location_is_enabled()) {
        ctx->menuItems.push_back(static_cast<int>(MenuItem::ShareLocation));
        items.emplace_back(tr("Share location"));
    }
    if (ctx->isContact) {
        ctx->menuItems.push_back(static_cast<int>(MenuItem::Details));
        items.emplace_back(tr("Details"));
    } else if (ctx->isPrivateChannel) {
        ctx->menuItems.push_back(static_cast<int>(MenuItem::ChannelKey));
        items.emplace_back(tr("Channel key"));
    }
    if (!ctx->isContact && canShareChannel(ctx)) {
        ctx->menuItems.push_back(static_cast<int>(MenuItem::ChannelQr));
        items.emplace_back(tr("Share as QR code"));
        ctx->menuItems.push_back(static_cast<int>(MenuItem::ChannelUrl));
        items.emplace_back(tr("Channel URL"));
    }
    ctx->menuItems.push_back(static_cast<int>(MenuItem::Notifications));
    items.emplace_back(tr("Notifications"));
    ctx->menuItems.push_back(static_cast<int>(MenuItem::DeleteHistory));
    items.emplace_back(tr("Delete message history"));
    ctx->menuItems.push_back(static_cast<int>(MenuItem::Remove));
    items.emplace_back(ctx->isContact ? tr("Remove contact") : tr("Leave channel"));
    startSelection(ctx, Context::SelectKind::Menu, ctx->title.c_str(), items);
}

void onMenuSelected(Context* ctx, int32_t selected) {
    if (selected < 0 || selected >= static_cast<int32_t>(ctx->menuItems.size())) {
        return;
    }
    switch (static_cast<MenuItem>(ctx->menuItems[selected])) {
        case MenuItem::ShareLocation:
            shareLocation(ctx);
            break;
        case MenuItem::Details: {
            const ::std::string address = addressToHex(ctx->peer);
            const char* argv[] = { address.c_str() };
            startApp(CONTACT_DETAILS_APP_ID, 1, argv);
            break;
        }
        case MenuItem::ChannelKey:
            showChannelKey(ctx);
            break;
        case MenuItem::ChannelQr:
            showChannelQr(ctx);
            break;
        case MenuItem::ChannelUrl:
            showChannelUrl(ctx);
            break;
        case MenuItem::Notifications:
            {
                // The option that is selected now says so
                const bool all = mesh_get_conversation_notifications(getPeer(ctx), ctx->channel);
                const ::std::string current = ::std::string(" (") + tr("current") + ")";
                startSelection(ctx, Context::SelectKind::Notifications, tr("Notifications"), {
                    ::std::string(tr("All messages")) + (all ? current : ""),
                    ::std::string(tr("None")) + (all ? "" : current)
                });
            }
            break;
        case MenuItem::DeleteHistory:
            startDeleteHistoryDialog(ctx);
            break;
        case MenuItem::Remove:
            startRemoveDialog(ctx);
            break;
    }
}

/** @return true when the conversation is gone and the app can close */
bool onRemoveResult(Context* ctx, int32_t result) {
    if (result != 0) {
        return false;
    }
    const error_t error = ctx->isContact ? mesh_remove_contact(&ctx->peer) : mesh_remove_channel(ctx->channel);
    if (error != ERROR_NONE && error != ERROR_NOT_FOUND) {
        LOG_E(TAG, "Failed to remove: %s", error_to_string(error));
        const char* reason = (error == ERROR_INVALID_ARGUMENT) ? tr("This channel can't be left.") : error_to_string(error);
        dialog::alert(ctx->appInstanceId, tr("Couldn't remove"), reason);
        return false;
    }
    return true;
}

int32_t appMain(int argc, char* argv[]) {
    Context ctx {};
    ctx.appInstanceId = app_scheduler_current_app_id();
    if (argc < 3) {
        return 1;
    }
    ctx.isContact = strcmp(argv[0], KIND_CONTACT) == 0;
    if (ctx.isContact) {
        if (!hexToAddress(argv[1], &ctx.peer)) {
            return 1;
        }
    } else {
        ctx.channel = (uint8_t)atoi(argv[1]);
        MeshChannel channel;
        ctx.isPrivateChannel = ctx.channel != 0 && getChannel(&ctx, &channel) && channel.name[0] != '#';
    }
    ctx.title = argv[2];

    TaskEventGroup eventGroup {};
    task_event_group_construct(&eventGroup);
    ctx.eventGroup = &eventGroup;
    check(task_event_group_claim_bit(&eventGroup, &ctx.menuBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&eventGroup, &ctx.loadOlderBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&eventGroup, &ctx.mapBit) == ERROR_NONE);
    ctx.mapsInstalled = isMapsInstalled();
    check(task_event_group_claim_bit(&eventGroup, &ctx.confirmBit) == ERROR_NONE);
    check(task_event_group_claim_bit(&eventGroup, &ctx.selectResultBit) == ERROR_NONE);

    AppEventSubscription appEvents {};
    check(app_event_subscribe(&appEvents, &eventGroup) == ERROR_NONE);
    MeshEventSubscription meshEvents {};
    check(mesh_event_subscribe(&meshEvents, &eventGroup) == ERROR_NONE);
    // After subscribing, so an event reports every later change
    ctx.backend = getActiveBackend();

    // The window shows up first, and the history follows
    // Without a window the app has no way to close, so it ends
    bool shouldClose = window_manager_open(ctx.appInstanceId, &eventGroup, &ctx.window, nullptr) != ERROR_NONE;
    buildWindow(&ctx);
    loadMessages(&ctx);
    mesh_mark_read(getPeer(&ctx), ctx.channel);
    if (beginUpdate(&ctx)) {
        showMessages(&ctx);
        window_manager_end(ctx.window);
    }

    while (!shouldClose) {
        uint32_t flags = 0;
        task_event_group_wait_any(&eventGroup, &flags, portMAX_DELAY);
        buildWindow(&ctx);

        if (flags & ctx.menuBit) {
            startMenu(&ctx);
        }
        if (flags & ctx.loadOlderBit) {
            loadOlderMessages(&ctx);
        }
        if (flags & ctx.mapBit) {
            lvgl_lock();
            const double latitude = ctx.mapLatitude;
            const double longitude = ctx.mapLongitude;
            lvgl_unlock();
            showOnMap(latitude, longitude);
        }
        if (flags & ctx.selectResultBit) {
            if (ctx.selectKind == Context::SelectKind::Menu) {
                onMenuSelected(&ctx, ctx.selectResult);
            } else if (ctx.selectResult == 0 || ctx.selectResult == 1) {
                // The first option is all messages, the second one is none. Other results mean that it was dismissed.
                const error_t error = mesh_set_conversation_notifications(getPeer(&ctx), ctx.channel, ctx.selectResult == 0);
                if (error != ERROR_NONE) {
                    LOG_E(TAG, "Failed to set the notifications: %s", error_to_string(error));
                }
            }
        }
        if (flags & ctx.confirmBit) {
            if (ctx.confirmKind == Context::Confirm::Remove) {
                shouldClose |= onRemoveResult(&ctx, ctx.confirmResult);
            } else {
                onDeleteHistoryResult(&ctx, ctx.confirmResult);
            }
        }

        MeshEvent meshEvent {};
        if (ctx.backend.empty()) {
            // Before the messages, which are filtered by it
            const auto backend = getActiveBackend();
            lvgl_lock();
            ctx.backend = backend;
            lvgl_unlock();
        }
        while (mesh_event_poll(&meshEvents, &meshEvent) == ERROR_NONE) {
            switch (meshEvent.type) {
                case MESH_EVENT_MESSAGE:
                    onMessage(&ctx, meshEvent.seq);
                    break;
                case MESH_EVENT_DELIVERY:
                    onDelivery(&ctx, meshEvent.seq, meshEvent.delivery, meshEvent.retry_attempt, meshEvent.retry_max, meshEvent.repeat_count);
                    break;
                case MESH_EVENT_STATE:
                    if (beginUpdate(&ctx)) {
                        updateStatus(&ctx);
                        window_manager_end(ctx.window);
                    }
                    break;
                default:
                    break;
            }
        }
        // Not only after a state event, as a full queue drops events
        if (isBackendReplaced(&ctx)) {
            LOG_I(TAG, "Closing, as the mesh network changed");
            shouldClose = true;
        }

        AppEvent event {};
        while (app_event_poll(&appEvents, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
                break;
            }
        }
    }

    window_manager_close(ctx.window);
    check(mesh_event_unsubscribe(&meshEvents) == ERROR_NONE);
    check(app_event_unsubscribe(&appEvents) == ERROR_NONE);
    task_event_group_destruct(&eventGroup);
    return 0;
}

} // namespace

extern const ::AppManifest conversationManifest = {
    .id = CONVERSATION_APP_ID,
    .name = "Mesh Conversation",
    .category = APP_CATEGORY_USER,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    .stack = { .depth = 6144, .desired_memory_capability = 0 },
};

} // namespace tt::app::meshchat

