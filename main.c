/*
    Pico + FreeRTOS + UART RX DMA + Task Notification
    ---------------------------------------------------------
    UART FIFO → DMA → DMA完了IRQ → 通知 → 受信タスク処理
    --- 構成 ---
        UART0 RX
        ↓
        DMA が RX FIFO から受信バッファへ転送
        ↓
        DMA 完了で IRQ0
        ↓
        ISR で vTaskNotifyGiveFromISR()
        ↓
        uart_rx_task が起床
        ↓
        受信データを printf / 解析
    ---------------------------------------------------------
        この版の仕様
        UART0
            GPIO0 = TX, GPIO1 = RX
            115200 bps
            受信長は 16バイト固定
            16バイト受信したら DMA 完了 IRQ
            ISR は通知だけ
            Task 側で受信内容を表示
            受信後、自動で次の 16 バイト受信を再開
            固定長にしてある理由は、最初に DMA と Notification の動線だけを確実に掴むため
*/
#include <stdio.h>
#include <string.h>
#include "pico/stdlib.h"
#include "hardware/uart.h"
#include "hardware/dma.h"
#include "hardware/irq.h"

#include "FreeRTOS.h"
#include "task.h"

#define UART_ID uart0
#define UART_BAUD 115200
#define UART_TX_PIN 0
#define UART_RX_PIN 1

#define RX_FRAME_SIZE 16

/* --------------------------------------------------------------------------------------------- */
static int led_init(void);
static void led_sw(void);
/* --------------------------------------------------------------------------------------------- */
static TaskHandle_t uart_rx_task_handle = NULL;
static int uart_rx_dma_chan = -1;
static uint8_t rx_buf[RX_FRAME_SIZE];

static void uart_rx_dma_start(void){
    while(uart_is_readable(UART_ID)){// 
        (void)uart_getc(UART_ID);
    }
    memset(rx_buf, 0, sizeof(rx_buf));
    // 読み込み元はUART DRレジスタ
    dma_channel_set_read_addr(uart_rx_dma_chan, &uart_get_hw(UART_ID)->dr, false);
    // 書き込み先は受信バッファ
    dma_channel_set_write_addr(uart_rx_dma_chan, rx_buf, false);
    // 16バイト受信完了、trueで開始
    dma_channel_set_trans_count(uart_rx_dma_chan, RX_FRAME_SIZE, true);
}
/* ISR：タスク起動 */
static void dma_handler(void)
{
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;
    // DMA IRQ0のうち自分のチャンネルの割り込みか確認
    if(dma_hw->ints0 & (1u<<uart_rx_dma_chan)){
        dma_hw->ints0 = (1u<<uart_rx_dma_chan); //割り込み要因クリア
        vTaskNotifyGiveFromISR(uart_rx_task_handle, &xHigherPriorityTaskWoken); //完了通知
        portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
    }    
}    

static void uart_rx_dma_init(void){
    uart_rx_dma_chan = dma_claim_unused_channel(true);
    dma_channel_config c = dma_channel_get_default_config(uart_rx_dma_chan); // default設定取得
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);  // 1byte単位
    channel_config_set_read_increment(&c, false);   // uart dr レジスタは固定アドレス
    channel_config_set_write_increment(&c, true);   // 受信アドレスはインクリメント
    channel_config_set_dreq(&c, uart_get_dreq(UART_ID, false)); // UARTRXのDREQで進める
    dma_channel_configure(uart_rx_dma_chan, &c,
            rx_buf,                     // write address
            &uart_get_hw(UART_ID)->dr,  // read address
            RX_FRAME_SIZE,              // 転送カウント
            false);                     // すぐには開始しない          
    dma_channel_set_irq0_enabled(uart_rx_dma_chan, true);
    irq_set_exclusive_handler(DMA_IRQ_0, dma_handler);
    irq_set_enabled(DMA_IRQ_0, true);
}

static void uart_hw_init(void){
    uart_init(UART_ID, UART_BAUD);
    gpio_set_function(UART_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(UART_RX_PIN, GPIO_FUNC_UART);
    uart_set_format(UART_ID, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(UART_ID, true);
}

static void uart_rx_task(void *pvParameters){
    (void)pvParameters;
    uart_hw_init();
    uart_rx_dma_init();
    printf("UART RX DMA task ready\r\n");
    printf("Send exactly %d bytes each time\r\n", RX_FRAME_SIZE);
    uart_rx_dma_start();
    while(true){
        uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
        if(notified == 0){
            printf("RX timeout\r\n");
            uart_rx_dma_start();
            continue;
        }
        printf("RX done: ");
        for(int i=0; i<RX_FRAME_SIZE; i++){
            printf("%02X ", rx_buf[i]);
        }
        printf("\r\n");
        printf("ASCII  : ");
        for(int i=0; i<RX_FRAME_SIZE; i++){
            char ch = (rx_buf[i] >= 32 && rx_buf[i] <= 126) ? (char)rx_buf[i] : '.';
            putchar(ch);
            putchar(' ');
        }
        printf("\r\n");
        // 次の受信を開始
        uart_rx_dma_start();
    }
}

int main(void)
{
    stdio_init_all();
    sleep_ms(2000);

    BaseType_t ret = xTaskCreate(uart_rx_task, "uart_rx", 512, NULL, 2, &uart_rx_task_handle);
    if(ret != pdPASS){
        panic("xTaskCreate failed\n");
    }

    vTaskStartScheduler();

    while (1) {
        tight_loop_contents();
    }
}

/* =================================================================================== */
static int led_init(void){
	gpio_init(PICO_DEFAULT_LED_PIN);
	gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
	return PICO_OK;
}
static void led_sw(void){
	static bool flag = true;
	gpio_put(PICO_DEFAULT_LED_PIN, flag);
	flag = !flag;
}

/* =================================================================================== */
void vApplicationMallocFailedHook(void)
{
    panic("FreeRTOS malloc failed\n");
}

void vApplicationStackOverflowHook(TaskHandle_t xTask, char *pcTaskName)
{
    (void)xTask;
    panic("FreeRTOS stack overflow: %s\n", pcTaskName);
}
