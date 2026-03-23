# Pico + FreeRTOS + UART RX DMA + Task Notification

Raspberry Pi Pico / RP2040 で、**UART RX を DMA で受信し、DMA 完了 IRQ から FreeRTOS タスクへ通知して処理する最小構成サンプル**です。

このサンプルでは、まずは動作の流れを確実に理解するために、**16バイト固定長受信**にしています。  
可変長受信やリングバッファ化の前に、まずは

- UART FIFO → DMA
- DMA 完了 → IRQ
- IRQ → Task Notification
- Task 側で受信処理
- 次回受信を再開

という流れをシンプルに確認することを目的にしています。

---

## 1. このプログラムの概要

構成は次の通りです。

```text
UART0 RX
  ↓
UART RX FIFO
  ↓
DMA が FIFO → rx_buf[] へ転送
  ↓
16バイト受信で DMA 完了
  ↓
DMA IRQ0 発生
  ↓
ISR で vTaskNotifyGiveFromISR()
  ↓
uart_rx_task が起床
  ↓
受信データを表示
  ↓
次の 16 バイト受信を再開

このサンプルの仕様:
    UART0 を使用
    GPIO0 = TX
    GPIO1 = RX
    115200 bps
    受信長は 16 バイト固定
    16 バイト受信したら DMA 完了 IRQ 発生
    ISR では通知だけ行う
    実際の受信データ処理は Task 側で行う
    処理後に次の受信を自動再開する
```
## 2. なぜ固定長 16 バイト受信にしているのか
ART の実務では、
    可変長パケット
    区切り文字
    タイムアウト
    リングバッファ
    フレーミングエラー処理
などを考える必要があります。

しかし最初から全部入れると、
「DMA が動かない原因が UART 設定なのか、DMA 設定なのか、RTOS 通知なのか」 が分かりにくくなります。

そこでこのサンプルでは、まず

DMA が開始できる
受信 16 バイトで止まる
IRQ が入る
タスクが起きる
再受信できる

という最短動線だけを確認できるようにしています。


## 3.主な関数の役割
uart_hw_init()          ：UART ハードウェアの初期化
uart_rx_dma_init()      ：DMA チャンネルの確保と設定
uart_rx_dma_start()     ：1回分の DMA 受信を開始
dma_handler()           ：DMA 完了 IRQ の ISR
uart_rx_task()          ：通知待ち、受信データ表示、次回受信開始


## 4.UART RX で DMA を使う設定の流れと、呼ぶ関数
UART RX DMA を設定する流れは、ざっくり言うと次の順番です。
1) UART を初期化する
2) DMA チャンネルを確保する
3) DMA 設定を作る
4) 転送元・転送先・転送回数を設定する
5) DMA 完了 IRQ を有効にする
6) DMA を開始する

以下で順番に説明します。

### 4.1 UART の初期化
```
static void uart_hw_init(void){
    uart_init(UART_ID, UART_BAUD);
    gpio_set_function(UART_TX_PIN, GPIO_FUNC_UART);
    gpio_set_function(UART_RX_PIN, GPIO_FUNC_UART);
    uart_set_format(UART_ID, 8, 1, UART_PARITY_NONE);
    uart_set_fifo_enabled(UART_ID, true);
}
```
【呼んでいる関数】 
uart_init(UART_ID, UART_BAUD)

UART の基本初期化です。
ここでボーレートを設定します。

gpio_set_function(pin, GPIO_FUNC_UART)

GPIO ピンを UART 機能に切り替えます。
GPIO0 を TX、GPIO1 を RX に割り当てています。

uart_set_format(UART_ID, 8, 1, UART_PARITY_NONE)

データ長・ストップビット・パリティを設定します。
このサンプルでは 8N1 です。

uart_set_fifo_enabled(UART_ID, true)

UART FIFO を有効にします。
DMA は UART のデータレジスタを読みに行きますが、実際には RX FIFO と連動して動きます。
FIFO を有効にしておくと、1文字ずつ CPU が取りに行かなくても、UART 側で受信データをある程度ためられます。


### 4.2 DMA チャンネルの確保
次に DMA の空きチャンネルを確保します。
```
uart_rx_dma_chan = dma_claim_unused_channel(true);
dma_claim_unused_channel(true)
```
未使用の DMA チャンネルを 1つ確保します。

true を渡すと、確保できなかった場合に panic します
返り値は DMA チャンネル番号です

RP2040 には複数の DMA チャンネルがあるため、まず 1本確保して、その番号を以後使います。

### 4.3 DMA のデフォルト設定を取得
```
dma_channel_config c = dma_channel_get_default_config(uart_rx_dma_chan);
```
dma_channel_get_default_config(channel)

指定した DMA チャンネル用の初期設定テンプレートを取得します。

この返り値 dma_channel_config は、DMA の動きを決める設定構造体です。
以後、これに対して

転送サイズ
アドレスのインクリメント有無
DREQ ソース
など設定します

### 4.4DMA 設定を作る
```
channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
channel_config_set_read_increment(&c, false);
channel_config_set_write_increment(&c, true);
channel_config_set_dreq(&c, uart_get_dreq(UART_ID, false));
```
ここが UART RX DMA の中心設定です。

channel_config_set_transfer_data_size(&c, DMA_SIZE_8)

1回の転送単位を 8bit に設定します。

UART の 1文字は通常 1バイトなので、RX では DMA_SIZE_8 が自然です。

-----------------------------------------------------------------
channel_config_set_read_increment(&c, false)

読み込み元アドレスを固定します。

今回の読み込み元は UART のデータレジスタ dr です。
```
&uart_get_hw(UART_ID)->dr
```
UART のデータレジスタは毎回同じアドレスなので、ここはインクリメントしてはいけません。
もし true にすると、DMA は存在しない次のアドレス、さらに次のアドレス…と読み進めてしまい、正しく動きません。

-----------------------------------------------------------------
channel_config_set_write_increment(&c, true)
書き込み先アドレスをインクリメントします。

書き込み先は rx_buf です。
受信 1バイト目を rx_buf[0]、2バイト目を rx_buf[1]…のように格納したいので、書き込み先は増えていく必要があります。


-----------------------------------------------------------------
channel_config_set_dreq(&c, uart_get_dreq(UART_ID, false))

DMA をどの DREQ で進めるかを設定します。

ここが UART RX DMA の重要ポイントです。

uart_get_dreq(UART_ID, false)
false は RX 側を意味する
つまり UART RX 用の DREQ を DMA に接続している

これにより、UART 側に受信データが来たときだけ DMA が 1回ずつ進むようになります。

### 4.5 DMA チャンネルへ設定を書き込む
```
dma_channel_configure(uart_rx_dma_chan, &c,
        rx_buf,
        &uart_get_hw(UART_ID)->dr,
        RX_FRAME_SIZE,
        false);
```
dma_channel_configure()

DMA チャンネルに対して、実際の転送条件をまとめて設定する関数です。

引数の意味は以下の通りです。

第1引数: DMA チャンネル番号
第2引数: 設定構造体
第3引数: 書き込み先アドレス
第4引数: 読み込み元アドレス
第5引数: 転送回数
第6引数: 即時開始するかどうか

このコードでは

書き込み先: rx_buf
読み込み元: UART DR
転送回数: 16
すぐには開始しない: false

となっています。

ここでは「設定だけして、開始は後で行う」という形です。


### 4.6 DMA 完了 IRQ の設定
```
dma_channel_set_irq0_enabled(uart_rx_dma_chan, true);
irq_set_exclusive_handler(DMA_IRQ_0, dma_handler);
irq_set_enabled(DMA_IRQ_0, true);
dma_channel_set_irq0_enabled(channel, true)
```
指定 DMA チャンネルについて、DMA IRQ0 を有効にします。

irq_set_exclusive_handler(DMA_IRQ_0, dma_handler)

DMA IRQ0 が発生したときに呼ばれる ISR を登録します。

irq_set_enabled(DMA_IRQ_0, true)

NVIC 側で DMA IRQ0 を有効にします。

これを忘れると、DMA 完了しても ISR が呼ばれません。

### 4.7 DMA 転送の開始
実際の受信開始は uart_rx_dma_start() で行います。
```
static void uart_rx_dma_start(void){
    while(uart_is_readable(UART_ID)){
        (void)uart_getc(UART_ID);
    }
    memset(rx_buf, 0, sizeof(rx_buf));
    dma_channel_set_read_addr(uart_rx_dma_chan, &uart_get_hw(UART_ID)->dr, false);
    dma_channel_set_write_addr(uart_rx_dma_chan, rx_buf, false);
    dma_channel_set_trans_count(uart_rx_dma_chan, RX_FRAME_SIZE, true);
}
```
ここで呼んでいる関数
uart_is_readable(UART_ID)

UART FIFO に未読データがあるか確認します。

uart_getc(UART_ID)

FIFO に残っている古いデータを捨てます。
前回のテストデータが残っていると、次の受信フレームに混ざるため、最初に掃除しています。

memset(rx_buf, 0, sizeof(rx_buf))

受信前にバッファを 0 クリアしています。
必須ではありませんが、デバッグ時に見やすくなります。

dma_channel_set_read_addr(channel, addr, false)

DMA の読み込み元を設定します。
今回は UART DR レジスタです。

dma_channel_set_write_addr(channel, addr, false)

DMA の書き込み先を設定します。
今回は rx_buf です。

dma_channel_set_trans_count(channel, count, true)

転送回数を設定し、true により DMA を開始します。

この関数が実質的な「受信開始トリガ」です。


## 5. DREQとはなにか
DREQ は Data Request の略です。
RP2040 では、DMA を「いつ 1回進めてよいか」を周辺回路が知らせる仕組みとして使われます。

DMA は単独では、
「今、データを読んでよいタイミングかどうか」
を知りません。

たとえば UART RX の場合、DMA が勝手に UART DR を読み続けても、

まだ受信データが来ていない
FIFO にデータがない

ということがあります。

そこで UART は、受信データが読める状態になったら DREQ を出す ことで、DMA に

「今なら 1バイト読んでよい」

と知らせます。



### 5.1 このサンプルでの DREQ の意味

このコードでは
```
channel_config_set_dreq(&c, uart_get_dreq(UART_ID, false));
```
としているので、DMA は UART0 RX の DREQ に従って動きます。

つまり DMA は、

データが来ていないときは進まない
1文字受信されるたびに進む
16回進んだら完了 IRQ を出す

という動作になります。

### 5.2 DREQ を使わないとどうなるか

もし DREQ を設定せず、DMA を常時走らせるような設定にすると、
DMA は UART 側の準備ができていないのに読み出そうとしてしまい、意図した UART 受信にはなりません。

UART や SPI のような周辺回路相手の DMA では、
DREQ は「DMA を適切なタイミングで進めるための流量制御」 と考えると分かりやすいです。

### 5.3 TX と RX で DREQ は別

uart_get_dreq() の第2引数は TX/RX を区別します。

uart_get_dreq(UART_ID, true) → TX 用 DREQ
uart_get_dreq(UART_ID, false) → RX 用 DREQ

今回やりたいのは UART 受信なので、false を指定しています。

## 6 dma_channel_config の設定内容

このサンプルで使っている dma_channel_config の各設定を、もう少し整理しておきます。
```
dma_channel_config c = dma_channel_get_default_config(uart_rx_dma_chan);

channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
channel_config_set_read_increment(&c, false);
channel_config_set_write_increment(&c, true);
channel_config_set_dreq(&c, uart_get_dreq(UART_ID, false));
```
### 6.1 転送サイズ
```
channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
```
UART の 1文字は 1バイトなので、8bit 転送です。

もし 16bit や 32bit にすると、UART DR との整合が崩れ、受信データの扱いが不自然になります。
UART RX DMA では通常 DMA_SIZE_8 を使います。

### 6.2 読み込み元アドレスの増分
channel_config_set_read_increment(&c, false);

読み込み元は UART データレジスタです。
```
&uart_get_hw(UART_ID)->dr
```
このアドレスは固定です。
毎回同じレジスタから読むので、インクリメントしません。

### 6.3 書き込み先アドレスの増分
```
channel_config_set_write_increment(&c, true);
```
書き込み先はメモリ上の配列 rx_buf[] です。
配列に順番に格納したいので、こちらはインクリメントします。

### 6.4 DREQ の設定
```
channel_config_set_dreq(&c, uart_get_dreq(UART_ID, false));
```
UART RX データが到着したタイミングだけ DMA が 1回進みます。
これが UART RX DMA の肝です。

### 6.5 この設定の意味を一文でいうと

この DMA 設定は、次の意味になります。

「UART0 の受信データレジスタから、受信データが来たタイミングで 1バイトずつ読み出し、
　rx_buf[] に 16バイト書き込む」

## 7. DMA 完了 IRQ と ISR の役割

ISR は次のようになっています。
```
static void dma_handler(void)
{
    BaseType_t xHigherPriorityTaskWoken = pdFALSE;

    if(dma_hw->ints0 & (1u<<uart_rx_dma_chan)){
        dma_hw->ints0 = (1u<<uart_rx_dma_chan);
        vTaskNotifyGiveFromISR(uart_rx_task_handle, &xHigherPriorityTaskWoken);
        portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
    }    
}
```
### 7.1 割り込み要因の確認
```
if(dma_hw->ints0 & (1u<<uart_rx_dma_chan))
```
DMA IRQ0 に複数チャンネルがぶら下がるため、
「本当に自分の DMA チャンネルの完了か」を確認しています。

### 7.2 割り込みフラグのクリア
```
dma_hw->ints0 = (1u<<uart_rx_dma_chan);
```
DMA 完了要因をクリアします。
これをしないと、割り込みが再度入り続けることがあります。

### 7-3 ISR では通知だけ行う
```
vTaskNotifyGiveFromISR(uart_rx_task_handle, &xHigherPriorityTaskWoken);
```
このサンプルの方針は、ISR で重い処理をしない ことです。

ISR でやっているのは、
・割り込み要因の確認
・フラグクリア
・タスク通知
だけです。

printf や解析処理を ISR に書くと、処理時間が長くなり、システム全体の応答性が悪くなります。
そのため、実データ処理は Task 側へ渡しています。

### 7.4 必要なら即座にタスクへ切り替える
```
portYIELD_FROM_ISR(xHigherPriorityTaskWoken);
```
通知によって、より高優先度のタスクが起床した場合、ISR 終了後すぐにそのタスクへ切り替えるためのマクロです。
これにより、DMA 完了後すぐ受信タスクを動かせます。

## 8.FreeRTOS の使い方の解説
このサンプルで使っている FreeRTOS の要点は次の 3つです。
・タスクを作る
・スケジューラを開始する
・ISR と Task の間を Task Notification でつなぐ
### 8-1. タスク作成
```
BaseType_t ret = xTaskCreate(
    uart_rx_task,
    "uart_rx",
    512,
    NULL,
    2,
    &uart_rx_task_handle
);
```
各引数の意味
・第1引数: タスク関数
・第2引数: タスク名
・第3引数: スタックサイズ
・第4引数: 引数
・第5引数: 優先度
・第6引数: タスクハンドル保存先

uart_rx_task_handle は後で ISR から通知を送るために必要です。


### 8.2 スケジューラ開始
vTaskStartScheduler();

これを呼ぶと FreeRTOS のスケジューラが動き始め、作成済みタスクが実行されます。

通常、ここまで来たら main() は戻りません。

### 8.3 タスク本体
```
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

        uart_rx_dma_start();
    }
}
```
### 8.4 (void)pvParameters; の意味

このタスク関数は FreeRTOS の規約で
```
void task_function(void *pvParameters)
```
という形を取ります。

このサンプルでは引数を使わないので、
```
(void)pvParameters;
```
として、未使用引数警告を消しています。
意味としては、この引数は意図的に使っていませんという宣言です。

### 8.5 ulTaskNotifyTake() で通知待ち
```
uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5000));
```
これは Task Notification を待つ FreeRTOS API です。

通知が来たら復帰
5秒経っても来なければタイムアウト
pdTRUE を指定しているので、受信した通知カウントは復帰時にクリアされます。

このサンプルでは、DMA 完了 IRQ からの通知をここで待っています。


### 8.6. なぜ Queue ではなく Task Notification なのか

ISR から Task を起こすだけなら、Task Notification はとても軽量です。

今回やりたいことは、
・ISR で「DMA 完了したよ」と知らせる
・Task を起こす
だけなので、Queue ほど大げさな仕組みは不要です。

Task Notification が向いている場面
・1対1の通知
・ISR → 特定タスクの起床
・高速・軽量に済ませたいとき

Queue が向いている場面
・データ本体を渡したい
・複数イベントを並べたい
・複数タスク間で汎用にやり取りしたい

このサンプルでは受信データ本体は rx_buf[] に既にあるため、ISR は「終わった」と知らせるだけで十分です。

## 9. 動作の時系列

このプログラムの実行の流れを時系列で並べると、次のようになります。
・main() で stdio_init_all() 実行
・xTaskCreate() で uart_rx_task 作成
・vTaskStartScheduler() で RTOS 開始
・uart_rx_task() 実行開始
・uart_hw_init() で UART 初期化
・uart_rx_dma_init() で DMA 初期化
・uart_rx_dma_start() で 16 バイト受信開始
・UART に 1文字来るたび DREQ により DMA が 1バイト転送
・16 バイトたまると DMA 完了 IRQ 発生
・dma_handler() が呼ばれる
・ISR で vTaskNotifyGiveFromISR()
・uart_rx_task が ulTaskNotifyTake() から復帰
・rx_buf[] を表示
・uart_rx_dma_start() で次回受信開始
・以後繰り返し

## 10. このサンプルの良い点

この構成の良い点は次の通りです。

CPU が 1文字ごとの受信割り込みを処理しなくてよい
一定長受信までは DMA が自動で進めてくれる
ISR が短く、安全
データ処理は Task 側に分離されていて見通しが良い
FreeRTOS と DMA の接続方法が分かりやすい

## 11. このサンプルの限界

最小構成なので、実務では次の点を拡張する必要があります。

可変長受信に対応したい
改行終端やパケットヘッダでフレーム化したい
タイムアウト時の扱いを厳密にしたい
連続ストリーム受信したい
リングバッファ化したい
エラー検出を追加したい
DMA 再開とタスク処理の競合をより厳密に管理したい

本サンプルは、そこへ進む前の
「UART RX DMA + IRQ + RTOS 通知」の最短理解用 です。


## 12. 関数一覧まとめ
### UART 関連
uart_init()
gpio_set_function()
uart_set_format()
uart_set_fifo_enabled()
uart_is_readable()
uart_getc()
uart_get_hw()
uart_get_dreq()
### DMA 関連
dma_claim_unused_channel()
dma_channel_get_default_config()
channel_config_set_transfer_data_size()
channel_config_set_read_increment()
channel_config_set_write_increment()
channel_config_set_dreq()
dma_channel_configure()
dma_channel_set_irq0_enabled()
dma_channel_set_read_addr()
dma_channel_set_write_addr()
dma_channel_set_trans_count()
### IRQ 関連
irq_set_exclusive_handler()
irq_set_enabled()
### FreeRTOS 関連
xTaskCreate()
vTaskStartScheduler()
ulTaskNotifyTake()
vTaskNotifyGiveFromISR()
portYIELD_FROM_ISR()


### 14. まとめ

このサンプルは、RP2040 で
・UART RX
・DMA
・DMA 完了 IRQ
・FreeRTOS Task Notification
をどうつなぐかを、最小構成で確認するためのコードです。

特に重要なのは次の 4点です。
・UART RX DMA では、読み込み元は UART DR 固定、書き込み先はバッファ増分
・DMA は DREQ によって、UART にデータが来たタイミングで進む
・ISR では重い処理をせず、通知だけ
・実際の受信処理は FreeRTOS タスク側 で行う

・ART + DMA + RTOS を最初に学ぶ入口として、かなり扱いやすい構成です。
















