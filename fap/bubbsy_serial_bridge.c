#include <furi.h>
#include <furi_hal.h>
#include <furi_hal_usb.h>
#include <furi_hal_usb_cdc.h>
#include <furi_hal_serial.h>
#include <furi_hal_serial_control.h>
#include <furi/core/stream_buffer.h>
#include <gui/gui.h>
#include <gui/view_dispatcher.h>
#include <gui/view.h>
#include <storage/storage.h>
#include <notification/notification_messages.h>
#include <applications/services/cli/cli_vcp.h>

#define TAG "BubbsySerialBridge"
#define EXFIL_DIR EXT_PATH("bubbsy_exfil")
#define STREAM_BUF_SIZE (4096)
#define CHUNK_BUF_SIZE (256)
#define HEADER_PREFIX ">>>BUBBSY_FILE:"
#define FOOTER_PREFIX ">>>BUBBSY_EOF<<<"
#define PING_PREFIX ">>>BUBBSY_PING<<<"

typedef enum {
    TransportUsbVcp,
    TransportGpioUsart,
    TransportMax,
} TransportType;

typedef enum {
    StateIdle,
    StateReceiving,
    StateSaved,
    StateError,
} BridgeState;

typedef struct {
    TransportType transport;
    uint32_t baud_rate;
    BridgeState state;
    bool usb_connected;
    bool dtr_active;
    char current_filename[64];
    uint32_t total_bytes_received;
    uint32_t file_bytes_received;
    uint32_t file_expected_size;
    uint32_t transfer_rate_bps;
    uint32_t buffer_usage_pct;
    char status_msg[32];
} BridgeModel;

typedef struct {
    Gui* gui;
    ViewDispatcher* view_dispatcher;
    View* view;
    NotificationApp* notifications;
    Storage* storage;

    TransportType transport;
    uint32_t baud_rate;
    BridgeState state;

    bool usb_connected;
    bool dtr_active;

    CliVcp* cli_vcp;
    FuriHalSerialHandle* serial_handle;

    FuriStreamBuffer* rx_stream;
    FuriThread* worker_thread;
    FuriMutex* mutex;

    char current_filename[64];
    uint32_t total_bytes_received;
    uint32_t file_bytes_received;
    uint32_t file_expected_size;
    uint32_t last_calc_tick;
    uint32_t last_calc_bytes;
    uint32_t transfer_rate_bps;

    File* active_file;
    bool in_framed_mode;
    uint32_t last_rx_tick;

    char status_msg[32];
    volatile bool running;
} BubbsySerialBridgeApp;

static const uint32_t SUPPORTED_BAUDS[] = {115200, 230400, 460800, 921600, 57600, 38400, 9600};
#define BAUD_COUNT (sizeof(SUPPORTED_BAUDS) / sizeof(SUPPORTED_BAUDS[0]))

/* --- Forward Declarations --- */
static void bridge_start_transport(BubbsySerialBridgeApp* app);
static void bridge_stop_transport(BubbsySerialBridgeApp* app);
static void bridge_tx_bytes(BubbsySerialBridgeApp* app, const uint8_t* data, size_t len);

/* --- USB CDC Callbacks (ISR Context) --- */
static void cdc_rx_callback(void* context) {
    BubbsySerialBridgeApp* app = (BubbsySerialBridgeApp*)context;
    if(!app || !app->rx_stream) return;

    uint8_t buf[64];
    int32_t len = 0;
    while((len = furi_hal_cdc_receive(0, buf, sizeof(buf))) > 0) {
        furi_stream_buffer_send(app->rx_stream, buf, len, 0);
    }
}

static void cdc_state_callback(void* context, CdcState state) {
    BubbsySerialBridgeApp* app = (BubbsySerialBridgeApp*)context;
    if(!app) return;
    app->usb_connected = (state == CdcStateConnected);
}

static void cdc_ctrl_line_callback(void* context, CdcCtrlLine ctrl_lines) {
    BubbsySerialBridgeApp* app = (BubbsySerialBridgeApp*)context;
    if(!app) return;
    app->dtr_active = ((ctrl_lines & CdcCtrlLineDTR) != 0);
}

static CdcCallbacks cdc_callbacks = {
    .tx_ep_callback = NULL,
    .rx_ep_callback = cdc_rx_callback,
    .state_callback = cdc_state_callback,
    .ctrl_line_callback = cdc_ctrl_line_callback,
    .config_callback = NULL,
};

/* --- UART Callbacks (ISR Context) --- */
static void uart_rx_callback(
    FuriHalSerialHandle* handle,
    FuriHalSerialRxEvent event,
    void* context) {
    BubbsySerialBridgeApp* app = (BubbsySerialBridgeApp*)context;
    if(!app || !app->rx_stream) return;

    if(event & FuriHalSerialRxEventData) {
        while(furi_hal_serial_async_rx_available(handle)) {
            uint8_t byte = furi_hal_serial_async_rx(handle);
            furi_stream_buffer_send(app->rx_stream, &byte, 1, 0);
        }
    }
}

/* --- Transport Control --- */
static void bridge_start_transport(BubbsySerialBridgeApp* app) {
    if(app->transport == TransportUsbVcp) {
        if(!app->cli_vcp) {
            app->cli_vcp = furi_record_open(RECORD_CLI_VCP);
            if(app->cli_vcp) {
                cli_vcp_disable(app->cli_vcp);
            }
        }
        furi_hal_cdc_set_callbacks(0, &cdc_callbacks, app);
        snprintf(app->status_msg, sizeof(app->status_msg), "USB CDC Active");
    } else if(app->transport == TransportGpioUsart) {
        if(!app->serial_handle) {
            app->serial_handle = furi_hal_serial_control_acquire(FuriHalSerialIdUsart);
        }
        if(app->serial_handle) {
            furi_hal_serial_init(app->serial_handle, app->baud_rate);
            furi_hal_serial_enable_direction(app->serial_handle, FuriHalSerialDirectionRx);
            furi_hal_serial_enable_direction(app->serial_handle, FuriHalSerialDirectionTx);
            furi_hal_serial_async_rx_start(app->serial_handle, uart_rx_callback, app, false);
            snprintf(app->status_msg, sizeof(app->status_msg), "USART P13/14 Active");
        } else {
            snprintf(app->status_msg, sizeof(app->status_msg), "USART Busy/Err");
        }
    }
}

static void bridge_stop_transport(BubbsySerialBridgeApp* app) {
    if(app->transport == TransportUsbVcp) {
        furi_hal_cdc_set_callbacks(0, NULL, NULL);
        if(app->cli_vcp) {
            cli_vcp_enable(app->cli_vcp);
            furi_record_close(RECORD_CLI_VCP);
            app->cli_vcp = NULL;
        }
    } else if(app->transport == TransportGpioUsart) {
        if(app->serial_handle) {
            furi_hal_serial_async_rx_stop(app->serial_handle);
            furi_hal_serial_disable_direction(app->serial_handle, FuriHalSerialDirectionRx);
            furi_hal_serial_disable_direction(app->serial_handle, FuriHalSerialDirectionTx);
            furi_hal_serial_deinit(app->serial_handle);
            furi_hal_serial_control_release(app->serial_handle);
            app->serial_handle = NULL;
        }
    }
}

static void bridge_tx_bytes(BubbsySerialBridgeApp* app, const uint8_t* data, size_t len) {
    if(!app || !data || len == 0) return;
    if(app->transport == TransportUsbVcp) {
        furi_hal_cdc_send(0, (uint8_t*)data, len);
    } else if(app->transport == TransportGpioUsart && app->serial_handle) {
        furi_hal_serial_tx(app->serial_handle, data, len);
        furi_hal_serial_tx_wait_complete(app->serial_handle);
    }
}

/* --- Storage & Framing Helpers --- */
static void sanitize_filename(char* dest, const char* src, size_t max_len) {
    size_t d = 0;
    // Strip leading path / slashes
    const char* start = src;
    const char* p = src;
    while(*p) {
        if(*p == '/' || *p == '\\') {
            start = p + 1;
        }
        p++;
    }

    for(size_t i = 0; start[i] != '\0' && d < (max_len - 1); i++) {
        char c = start[i];
        if(c >= 'A' && c <= 'Z') dest[d++] = c;
        else if(c >= 'a' && c <= 'z') dest[d++] = c;
        else if(c >= '0' && c <= '9') dest[d++] = c;
        else if(c == '.' || c == '_' || c == '-') dest[d++] = c;
        else dest[d++] = '_';
    }
    if(d == 0) {
        strncpy(dest, "exfil.bin", max_len);
    } else {
        dest[d] = '\0';
    }
}

static void close_active_file(BubbsySerialBridgeApp* app) {
    if(app->active_file) {
        storage_file_sync(app->active_file);
        storage_file_close(app->active_file);
        storage_file_free(app->active_file);
        app->active_file = NULL;
    }
}

static void open_raw_stream_file(BubbsySerialBridgeApp* app) {
    close_active_file(app);

    DateTime dt;
    furi_hal_rtc_get_datetime(&dt);
    snprintf(
        app->current_filename,
        sizeof(app->current_filename),
        "stream_%04u%02u%02u_%02u%02u%02u.log",
        dt.year,
        dt.month,
        dt.day,
        dt.hour,
        dt.minute,
        dt.second);

    char full_path[128];
    snprintf(full_path, sizeof(full_path), "%s/%s", EXFIL_DIR, app->current_filename);

    app->active_file = storage_file_alloc(app->storage);
    if(!storage_file_open(app->active_file, full_path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
        FURI_LOG_E(TAG, "Failed to open raw log file: %s", full_path);
        storage_file_free(app->active_file);
        app->active_file = NULL;
        app->state = StateError;
        snprintf(app->status_msg, sizeof(app->status_msg), "SD Open Error");
    } else {
        app->file_bytes_received = 0;
        app->file_expected_size = 0;
        app->in_framed_mode = false;
        app->state = StateReceiving;
        snprintf(app->status_msg, sizeof(app->status_msg), "Raw Log Ingest");
    }
}

/* --- Storage Worker Thread --- */
static int32_t storage_worker_thread(void* context) {
    BubbsySerialBridgeApp* app = (BubbsySerialBridgeApp*)context;
    uint8_t chunk[CHUNK_BUF_SIZE];
    char line_buf[128];
    size_t line_idx = 0;

    while(app->running) {
        size_t available = furi_stream_buffer_bytes_available(app->rx_stream);
        if(available == 0) {
            // Check idle flush for raw stream
            if(app->active_file && !app->in_framed_mode && app->file_bytes_received > 0) {
                uint32_t now = furi_get_tick();
                if((now - app->last_rx_tick) > 2000) {
                    furi_mutex_acquire(app->mutex, FuriWaitForever);
                    storage_file_sync(app->active_file);
                    app->state = StateSaved;
                    snprintf(app->status_msg, sizeof(app->status_msg), "Stream Synced");
                    furi_mutex_release(app->mutex);
                }
            }
            furi_delay_ms(25);
            continue;
        }

        size_t read_bytes = furi_stream_buffer_receive(app->rx_stream, chunk, sizeof(chunk), 20);
        if(read_bytes == 0) continue;

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        app->last_rx_tick = furi_get_tick();
        app->total_bytes_received += read_bytes;

        // Process chunk through parser
        for(size_t i = 0; i < read_bytes; i++) {
            uint8_t b = chunk[i];

            // If we are currently writing a framed file payload
            if(app->in_framed_mode && app->active_file) {
                // Check for footer token
                if(b == '>' || line_idx > 0) {
                    line_buf[line_idx++] = b;
                    if(line_idx < sizeof(FOOTER_PREFIX) - 1) {
                        if(strncmp(line_buf, FOOTER_PREFIX, line_idx) != 0) {
                            // Mismatch: flush buffered line bytes to file
                            storage_file_write(app->active_file, line_buf, line_idx);
                            app->file_bytes_received += line_idx;
                            line_idx = 0;
                        }
                    } else if(line_idx == sizeof(FOOTER_PREFIX) - 1) {
                        if(strncmp(line_buf, FOOTER_PREFIX, line_idx) == 0) {
                            // EOF footer matched!
                            close_active_file(app);
                            app->in_framed_mode = false;
                            line_idx = 0;
                            app->state = StateSaved;
                            snprintf(app->status_msg, sizeof(app->status_msg), "File Saved: OK");

                            // Send ACK back to host
                            char ack[64];
                            int ack_len = snprintf(
                                ack,
                                sizeof(ack),
                                ">>>BUBBSY_ACK:SAVED:%s:%lu<<<\r\n",
                                app->current_filename,
                                (unsigned long)app->file_bytes_received);
                            bridge_tx_bytes(app, (const uint8_t*)ack, ack_len);

                            // Notify user
                            notification_message(app->notifications, &sequence_success);
                        } else {
                            storage_file_write(app->active_file, line_buf, line_idx);
                            app->file_bytes_received += line_idx;
                            line_idx = 0;
                        }
                    }
                } else {
                    storage_file_write(app->active_file, &b, 1);
                    app->file_bytes_received++;

                    // If file reached exact expected size (if specified)
                    if(app->file_expected_size > 0 &&
                       app->file_bytes_received >= app->file_expected_size) {
                        close_active_file(app);
                        app->in_framed_mode = false;
                        app->state = StateSaved;
                        snprintf(app->status_msg, sizeof(app->status_msg), "Size Reached: OK");

                        char ack[64];
                        int ack_len = snprintf(
                            ack,
                            sizeof(ack),
                            ">>>BUBBSY_ACK:SAVED:%s:%lu<<<\r\n",
                            app->current_filename,
                            (unsigned long)app->file_bytes_received);
                        bridge_tx_bytes(app, (const uint8_t*)ack, ack_len);
                        notification_message(app->notifications, &sequence_success);
                    }
                }
            } else {
                // Header detection mode
                if(b == '>' || line_idx > 0) {
                    if(line_idx < sizeof(line_buf) - 1) {
                        line_buf[line_idx++] = b;
                        line_buf[line_idx] = '\0';
                    }

                    // Check for PING
                    if(strstr(line_buf, PING_PREFIX)) {
                        char pong[64];
                        int pong_len = snprintf(
                            pong, sizeof(pong), ">>>BUBBSY_PONG:v1.0:TRANSPORT_%u<<<\r\n", app->transport);
                        bridge_tx_bytes(app, (const uint8_t*)pong, pong_len);
                        line_idx = 0;
                    }
                    // Check for Framed File Header
                    else if(strstr(line_buf, HEADER_PREFIX) && strstr(line_buf, "<<<")) {
                        char* p_start = strstr(line_buf, HEADER_PREFIX) + strlen(HEADER_PREFIX);
                        char* p_colon = strchr(p_start, ':');
                        char raw_name[32] = {0};
                        uint32_t exp_size = 0;

                        if(p_colon) {
                            size_t nlen = p_colon - p_start;
                            if(nlen >= sizeof(raw_name)) nlen = sizeof(raw_name) - 1;
                            strncpy(raw_name, p_start, nlen);
                            raw_name[nlen] = '\0';
                            exp_size = strtoul(p_colon + 1, NULL, 10);
                        } else {
                            char* p_end = strstr(p_start, "<<<");
                            if(p_end) {
                                size_t nlen = p_end - p_start;
                                if(nlen >= sizeof(raw_name)) nlen = sizeof(raw_name) - 1;
                                strncpy(raw_name, p_start, nlen);
                                raw_name[nlen] = '\0';
                            }
                        }

                        sanitize_filename(app->current_filename, raw_name, sizeof(app->current_filename));
                        app->file_expected_size = exp_size;
                        app->file_bytes_received = 0;

                        close_active_file(app);
                        char full_path[128];
                        snprintf(full_path, sizeof(full_path), "%s/%s", EXFIL_DIR, app->current_filename);
                        app->active_file = storage_file_alloc(app->storage);

                        if(storage_file_open(app->active_file, full_path, FSAM_WRITE, FSOM_CREATE_ALWAYS)) {
                            app->in_framed_mode = true;
                            app->state = StateReceiving;
                            snprintf(app->status_msg, sizeof(app->status_msg), "Framed: Recv File");
                            char rdy[48];
                            int rlen = snprintf(rdy, sizeof(rdy), ">>>BUBBSY_READY:%s<<<\r\n", app->current_filename);
                            bridge_tx_bytes(app, (const uint8_t*)rdy, rlen);
                        } else {
                            storage_file_free(app->active_file);
                            app->active_file = NULL;
                            app->state = StateError;
                            snprintf(app->status_msg, sizeof(app->status_msg), "File Open Err");
                        }
                        line_idx = 0;
                    } else if(line_idx >= sizeof(line_buf) - 2) {
                        // Buffer full without match -> dump to raw stream
                        if(!app->active_file) open_raw_stream_file(app);
                        if(app->active_file) {
                            storage_file_write(app->active_file, line_buf, line_idx);
                            app->file_bytes_received += line_idx;
                        }
                        line_idx = 0;
                    }
                } else {
                    // Regular incoming byte outside framed header -> raw stream mode
                    if(!app->active_file) {
                        open_raw_stream_file(app);
                    }
                    if(app->active_file) {
                        storage_file_write(app->active_file, &b, 1);
                        app->file_bytes_received++;
                    }
                }
            }
        }

        // Throughput calculation every 250ms
        uint32_t now = furi_get_tick();
        uint32_t elapsed = now - app->last_calc_tick;
        if(elapsed >= 250) {
            uint32_t delta_bytes = app->total_bytes_received - app->last_calc_bytes;
            app->transfer_rate_bps = (delta_bytes * 1000) / elapsed;
            app->last_calc_bytes = app->total_bytes_received;
            app->last_calc_tick = now;
        }

        furi_mutex_release(app->mutex);
    }

    close_active_file(app);
    return 0;
}

/* --- GUI View Draw Callback --- */
static void bridge_view_draw_callback(Canvas* canvas, void* model_ptr) {
    BridgeModel* model = (BridgeModel*)model_ptr;
    if(!model) return;

    canvas_clear(canvas);

    // Title Banner
    canvas_set_color(canvas, ColorBlack);
    canvas_draw_box(canvas, 0, 0, 128, 12);
    canvas_set_color(canvas, ColorWhite);
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_str(canvas, 3, 9, "[BUBBSY] SERIAL EXFIL & SINK");

    canvas_set_color(canvas, ColorBlack);

    // Line 1: Transport & Port Status
    char line1[64];
    if(model->transport == TransportUsbVcp) {
        snprintf(
            line1,
            sizeof(line1),
            "Port: USB CDC (%s)",
            model->dtr_active ? "DTR High" : (model->usb_connected ? "Attached" : "Wait"));
    } else {
        snprintf(line1, sizeof(line1), "Port: GPIO P13/14 (%lub)", (unsigned long)model->baud_rate);
    }
    canvas_draw_str(canvas, 2, 22, line1);

    // Line 2: Status & Mode
    char line2[64];
    const char* state_str = "IDLE / LISTEN";
    if(model->state == StateReceiving) state_str = "RECEIVING...";
    else if(model->state == StateSaved) state_str = "SAVED TO SD";
    else if(model->state == StateError) state_str = "SD ERROR!";
    snprintf(line2, sizeof(line2), "State: %s", state_str);
    canvas_draw_str(canvas, 2, 32, line2);

    // Line 3: Active File Name
    char line3[96];
    snprintf(
        line3,
        sizeof(line3),
        "File: %s",
        model->current_filename[0] ? model->current_filename : "<waiting stream>");
    canvas_draw_str(canvas, 2, 42, line3);

    // Line 4: Transferred Bytes & Speed
    char line4[64];
    float speed_kb = (float)model->transfer_rate_bps / 1024.0f;
    if(model->total_bytes_received < 1024) {
        snprintf(line4, sizeof(line4), "Recv: %lu B  (%.1f KB/s)", (unsigned long)model->total_bytes_received, (double)speed_kb);
    } else if(model->total_bytes_received < (1024 * 1024)) {
        float kb = (float)model->total_bytes_received / 1024.0f;
        snprintf(line4, sizeof(line4), "Recv: %.1f KB  (%.1f KB/s)", (double)kb, (double)speed_kb);
    } else {
        float mb = (float)model->total_bytes_received / (1024.0f * 1024.0f);
        snprintf(line4, sizeof(line4), "Recv: %.2f MB  (%.1f KB/s)", (double)mb, (double)speed_kb);
    }
    canvas_draw_str(canvas, 2, 52, line4);

    // Bottom Navigation Bar
    canvas_set_font(canvas, FontSecondary);
    canvas_draw_line(canvas, 0, 54, 128, 54);
    canvas_draw_str(canvas, 2, 63, "< > Port  OK Flush  Back Exit");
}

/* --- GUI View Input Callback --- */
static bool bridge_view_input_callback(InputEvent* event, void* context) {
    BubbsySerialBridgeApp* app = (BubbsySerialBridgeApp*)context;
    if(!app) return false;

    if(event->type == InputTypeShort) {
        if(event->key == InputKeyLeft || event->key == InputKeyRight) {
            // Toggle Transport
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            bridge_stop_transport(app);
            app->transport = (app->transport == TransportUsbVcp) ? TransportGpioUsart : TransportUsbVcp;
            bridge_start_transport(app);
            furi_mutex_release(app->mutex);
            return true;
        } else if(event->key == InputKeyUp || event->key == InputKeyDown) {
            // Cycle baud rate in GPIO mode
            if(app->transport == TransportGpioUsart) {
                furi_mutex_acquire(app->mutex, FuriWaitForever);
                size_t idx = 0;
                for(size_t i = 0; i < BAUD_COUNT; i++) {
                    if(SUPPORTED_BAUDS[i] == app->baud_rate) {
                        idx = i;
                        break;
                    }
                }
                if(event->key == InputKeyUp) {
                    idx = (idx + 1) % BAUD_COUNT;
                } else {
                    idx = (idx + BAUD_COUNT - 1) % BAUD_COUNT;
                }
                app->baud_rate = SUPPORTED_BAUDS[idx];
                bridge_stop_transport(app);
                bridge_start_transport(app);
                furi_mutex_release(app->mutex);
                return true;
            }
        } else if(event->key == InputKeyOk) {
            // Manual Flush / New Stream
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            close_active_file(app);
            app->state = StateSaved;
            snprintf(app->status_msg, sizeof(app->status_msg), "Flushed to SD");
            furi_mutex_release(app->mutex);
            notification_message(app->notifications, &sequence_single_vibro);
            return true;
        } else if(event->key == InputKeyBack) {
            // Exit App
            view_dispatcher_stop(app->view_dispatcher);
            return true;
        }
    }
    return false;
}

/* --- Periodic Timer to Update View Model --- */
static void bridge_timer_callback(void* context) {
    BubbsySerialBridgeApp* app = (BubbsySerialBridgeApp*)context;
    if(!app) return;

    with_view_model(
        app->view,
        BridgeModel * model,
        {
            if(furi_mutex_acquire(app->mutex, 10) == FuriStatusOk) {
                model->transport = app->transport;
                model->baud_rate = app->baud_rate;
                model->state = app->state;
                model->usb_connected = app->usb_connected;
                model->dtr_active = app->dtr_active;
                strncpy(model->current_filename, app->current_filename, sizeof(model->current_filename));
                model->total_bytes_received = app->total_bytes_received;
                model->file_bytes_received = app->file_bytes_received;
                model->file_expected_size = app->file_expected_size;
                model->transfer_rate_bps = app->transfer_rate_bps;
                strncpy(model->status_msg, app->status_msg, sizeof(model->status_msg));
                furi_mutex_release(app->mutex);
            }
        },
        true);
}

/* --- App Entry & Teardown --- */
int32_t bubbsy_serial_bridge_app(void* p) {
    UNUSED(p);
    FURI_LOG_I(TAG, "Starting [Bubbsy] Serial Exfil & Bridge");

    BubbsySerialBridgeApp* app = malloc(sizeof(BubbsySerialBridgeApp));
    memset(app, 0, sizeof(BubbsySerialBridgeApp));

    app->transport = TransportUsbVcp;
    app->baud_rate = 115200;
    app->state = StateIdle;
    app->running = true;
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->rx_stream = furi_stream_buffer_alloc(STREAM_BUF_SIZE, 1);
    app->storage = furi_record_open(RECORD_STORAGE);
    app->notifications = furi_record_open(RECORD_NOTIFICATION);

    // Ensure exfil destination folder exists on microSD
    storage_simply_mkdir(app->storage, EXFIL_DIR);

    // Allocate GUI & ViewDispatcher
    app->gui = furi_record_open(RECORD_GUI);
    app->view_dispatcher = view_dispatcher_alloc();
    view_dispatcher_attach_to_gui(app->view_dispatcher, app->gui, ViewDispatcherTypeFullscreen);

    app->view = view_alloc();
    view_allocate_model(app->view, ViewModelTypeLocking, sizeof(BridgeModel));
    view_set_draw_callback(app->view, bridge_view_draw_callback);
    view_set_input_callback(app->view, bridge_view_input_callback);
    view_set_context(app->view, app);

    view_dispatcher_add_view(app->view_dispatcher, 0, app->view);
    view_dispatcher_switch_to_view(app->view_dispatcher, 0);

    // Start Worker Thread
    app->worker_thread = furi_thread_alloc();
    furi_thread_set_name(app->worker_thread, "BubbsySerialWr");
    furi_thread_set_stack_size(app->worker_thread, 3 * 1024);
    furi_thread_set_context(app->worker_thread, app);
    furi_thread_set_callback(app->worker_thread, storage_worker_thread);
    furi_thread_start(app->worker_thread);

    // Start initial transport
    bridge_start_transport(app);

    // Timer for UI refresh (8 FPS = 125ms)
    FuriTimer* timer = furi_timer_alloc(bridge_timer_callback, FuriTimerTypePeriodic, app);
    furi_timer_start(timer, 125);

    // Run ViewDispatcher Loop
    view_dispatcher_run(app->view_dispatcher);

    // Teardown
    FURI_LOG_I(TAG, "Shutting down [Bubbsy] Serial Exfil & Bridge");
    furi_timer_stop(timer);
    furi_timer_free(timer);

    bridge_stop_transport(app);

    app->running = false;
    furi_thread_join(app->worker_thread);
    furi_thread_free(app->worker_thread);

    view_dispatcher_remove_view(app->view_dispatcher, 0);
    view_free(app->view);
    view_dispatcher_free(app->view_dispatcher);

    furi_record_close(RECORD_GUI);
    furi_record_close(RECORD_STORAGE);
    furi_record_close(RECORD_NOTIFICATION);

    furi_stream_buffer_free(app->rx_stream);
    furi_mutex_free(app->mutex);
    free(app);

    return 0;
}
