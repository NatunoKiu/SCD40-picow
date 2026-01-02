#include <stdio.h>
#include <string.h>

#include "hardware/i2c.h"
#include "lwip/dns.h"
#include "lwip/err.h"
#include "lwip/pbuf.h"
#include "lwip/tcp.h"
#include "pico/cyw43_arch.h"
#include "pico/stdlib.h"
#include "secrets.h"

#define SCD40_ADDR 0x62
#define SDA_PIN 4
#define SCL_PIN 5

// HTTP通信用
typedef struct {
    ip_addr_t server_ip;
    struct tcp_pcb* pcb;
    bool complete;
    bool connected;
    char request[512];
    char response[256];
} http_state_t;

static http_state_t http_state;

void scd40_init() {
    i2c_init(i2c0, 100000);
    gpio_set_function(SDA_PIN, GPIO_FUNC_I2C);
    gpio_set_function(SCL_PIN, GPIO_FUNC_I2C);
    gpio_pull_up(SDA_PIN);
    gpio_pull_up(SCL_PIN);

    sleep_ms(1000);

    uint8_t stop[2] = {0x3F, 0x86};
    i2c_write_blocking(i2c0, SCD40_ADDR, stop, 2, false);
    sleep_ms(500);

    uint8_t start[2] = {0x21, 0xB1};
    i2c_write_blocking(i2c0, SCD40_ADDR, start, 2, false);
}

// 読み取り
bool scd40_read(uint16_t* co2, float* temp, float* hum) {
    uint8_t read[2] = {0xEC, 0x05};
    int ret = i2c_write_blocking(i2c0, SCD40_ADDR, read, 2, false);
    printf("I2C書き込み: %d\n", ret);
    sleep_ms(5);

    uint8_t data[9];
    ret = i2c_read_blocking(i2c0, SCD40_ADDR, data, 9, false);
    printf("I2C読み取り: %d (期待値: 9)\n", ret);

    if (ret != 9) {
        printf("読み取りエラー\n");
        return false;
    }

    printf("生データ: ");
    for (int i = 0; i < 9; i++) {
        printf("%02X ", data[i]);
    }
    printf("\n");

    *co2 = (data[0] << 8) | data[1];

    printf("data[0]=0x%02X, data[1]=0x%02X\n", data[0], data[1]);
    printf("計算: (0x%02X << 8) | 0x%02X = %d\n", data[0], data[1], *co2);

    uint16_t temp_raw = (data[3] << 8) | data[4];
    *temp = -45.0 + 175.0 * temp_raw / 65536.0;

    uint16_t hum_raw = (data[6] << 8) | data[7];
    *hum = 100.0 * hum_raw / 65536.0;

    return true;
}

// TCPコールバック関数
static err_t tcp_client_recv(void* arg, struct tcp_pcb* tpcb, struct pbuf* p,
                             err_t err) {
    if (p == NULL) {
        tcp_close(tpcb);
        http_state.complete = true;
        printf("接続終了\n");
        return ERR_OK;
    }

    // レスポンスを受信
    if (p->tot_len > 0) {
        int copy_len = p->tot_len < sizeof(http_state.response) - 1
                           ? p->tot_len
                           : sizeof(http_state.response) - 1;
        pbuf_copy_partial(p, http_state.response, copy_len, 0);
        http_state.response[copy_len] = '\0';
        printf("受信: %s\n", http_state.response);
    }

    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);

    return ERR_OK;
}

static err_t tcp_client_connected(void* arg, struct tcp_pcb* tpcb, err_t err) {
    if (err != ERR_OK) {
        printf("接続失敗: %d\n", err);
        http_state.complete = true;
        return err;
    }

    printf("接続成功\n");
    http_state.connected = true;

    printf("HTTPリクエスト送信...\n");
    err = tcp_write(tpcb, http_state.request, strlen(http_state.request),
                    TCP_WRITE_FLAG_COPY);
    if (err != ERR_OK) {
        printf("送信失敗: %d\n", err);
        tcp_close(tpcb);
        http_state.complete = true;
        return err;
    }

    tcp_output(tpcb);
    printf("送信完了\n");

    return ERR_OK;
}

static void tcp_client_err(void* arg, err_t err) {
    printf("TCPエラー: %d\n", err);
    http_state.complete = true;
}

// DNS解決コールバック
static void dns_found(const char* name, const ip_addr_t* ipaddr,
                      void* callback_arg) {
    if (ipaddr) {
        http_state.server_ip = *ipaddr;
        printf("DNS解決成功: %s\n", ip4addr_ntoa(ipaddr));
    } else {
        printf("DNS解決失敗\n");
        http_state.complete = true;
    }
}

// HTTPリクエスト送信
bool send_to_sheets(uint16_t co2, float temp, float hum) {
    printf("\n=== スプレッドシートに送信 ===\n");

    // 状態初期化
    memset(&http_state, 0, sizeof(http_state));

    // HTTPリクエスト作成
    snprintf(http_state.request, sizeof(http_state.request),
             "GET /?co2=%d&temp=%.2f&hum=%.2f HTTP/1.1\r\n"
             "Host: %s\r\n"
             "Connection: close\r\n"
             "\r\n",
             co2, temp, hum, SERVER_HOST);

    printf("リクエスト:\n%s\n", http_state.request);

    // DNS解決
    printf("DNS解決中: %s\n", SERVER_HOST);
    err_t err =
        dns_gethostbyname(SERVER_HOST, &http_state.server_ip, dns_found, NULL);

    if (err == ERR_INPROGRESS) {
        // DNS解決待ち
        absolute_time_t timeout = make_timeout_time_ms(10000);
        while (ip_addr_isany(&http_state.server_ip) && !time_reached(timeout)) {
            cyw43_arch_poll();
            sleep_ms(10);
        }

        if (ip_addr_isany(&http_state.server_ip)) {
            printf("DNS解決タイムアウト\n");
            return false;
        }
    } else if (err != ERR_OK) {
        printf("DNS解決エラー: %d\n", err);
        return false;
    }

    // TCP接続
    http_state.pcb = tcp_new();
    if (!http_state.pcb) {
        printf("TCP PCB作成失敗\n");
        return false;
    }

    tcp_arg(http_state.pcb, NULL);
    tcp_recv(http_state.pcb, tcp_client_recv);
    tcp_err(http_state.pcb, tcp_client_err);

    printf("TCP接続中: %s:%d\n", ip4addr_ntoa(&http_state.server_ip),
           SERVER_PORT);
    err = tcp_connect(http_state.pcb, &http_state.server_ip, SERVER_PORT,
                      tcp_client_connected);

    if (err != ERR_OK) {
        printf("TCP接続開始失敗: %d\n", err);
        tcp_close(http_state.pcb);
        return false;
    }

    // 完了待ち
    absolute_time_t timeout = make_timeout_time_ms(15000);
    while (!http_state.complete && !time_reached(timeout)) {
        cyw43_arch_poll();
        sleep_ms(10);
    }

    if (!http_state.complete) {
        printf("送信タイムアウト\n");
        tcp_abort(http_state.pcb);
        return false;
    }

    printf("=== 送信完了 ===\n");
    return true;
}

int main() {
    stdio_init_all();
    sleep_ms(2000);

    printf("\n=== SCD40 WiFiロガー起動 ===\n");

    // WiFi初期化
    if (cyw43_arch_init()) {
        printf("WiFi初期化失敗\n");
        return 1;
    }

    cyw43_arch_enable_sta_mode();

    printf("WiFi接続中: %s\n", WIFI_SSID);
    if (cyw43_arch_wifi_connect_timeout_ms(WIFI_SSID, WIFI_PASSWORD,
                                           CYW43_AUTH_WPA2_AES_PSK, 30000)) {
        printf("WiFi接続失敗\n");
        return 1;
    }

    printf("WiFi接続成功\n");

    scd40_init();
    printf("SCD40初期化完了\n");

    sleep_ms(5000);

    int count = 1;
    while (1) {
        uint16_t co2;
        float temp, hum;

        printf("\n--- 測定 #%d ---\n", count++);

        if (scd40_read(&co2, &temp, &hum)) {
            printf("CO2: %d ppm\n", co2);
            printf("温度: %.2f ℃\n", temp);
            printf("湿度: %.2f %%\n", hum);

            if (send_to_sheets(co2, temp, hum)) {
                printf("データ送信成功\n");
            } else {
                printf("データ送信失敗\n");
            }
        } else {
            printf("測定エラー\n");
        }

        printf("\n次の測定まで10秒待機...\n");
        sleep_ms(10000);
    }

    cyw43_arch_deinit();
    return 0;
}