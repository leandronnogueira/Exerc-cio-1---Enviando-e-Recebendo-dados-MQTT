#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "hardware/adc.h"
#include "lwip/apps/mqtt.h"
#include "bsp/board.h"


#define END_MQTT "34.243.217.54" // broker mqtt emqx

#define TOPICO_TEMP "/Leandro/240025670/temperatura"
#define TOPICO_LED  "/Leandro/240025670/led"

/*
 * Estrutura para armazenar as informações do cliente MQTT
 * identificador, usuário e senha...
 */
struct mqtt_connect_client_info_t info_cliente =
{
    "", /*Identificador do Usuário*/
    NULL, /*Usuário*/
    NULL, /*Senha*/
    0, /*Tempo de keep alive*/
    NULL, /*Tópico do Ultimo desejo*/
    NULL, /*Mensagem do Ultimo desejo*/
    0, /*Quality Of Service do ultimo desejo*/
    0 /*Ultimo Desejo Retentivo*/
};

// Ponteiro global pro cliente, preciso dele no laço pra publicar a temperatura
static mqtt_client_t *mqtt_cliente;

// Intervalo do piscar em segundos. Zero quer dizer LED parado/apagado.
// Marquei como volatile porque é alterado dentro do callback (contexto lwIP)
// e lido no laço principal.
static volatile int intervalo_led_s = 0;

// Guardo aqui o último tópico que chegou. Os callbacks de "tópico" e de "dados"
// são separados, então preciso lembrar em qual tópico estou pra saber como
// tratar o conteúdo recebido.
static char topico_atual[128];

/*
 * Lê o sensor de temperatura interno. Ele fica no canal 4 do ADC.
 * A conta é a do datasheet: converte a leitura de 12 bits pra tensão e depois
 * pra graus Celsius.
 */
float ler_temperatura_cpu() {
    adc_select_input(4);
    uint16_t leitura = adc_read();
    const float conversao = 3.3f / (1 << 12); // ADC de 12 bits, referência 3.3V
    float tensao = leitura * conversao;
    return 27.0f - (tensao - 0.706f) / 0.001721f;
}

/*
 * Callback (Evento/Interrupção) mqtt_dados_recebidos_cb, utilizada para realizar a leitura dos
 * dados recebidos através dos tópicos MQTT
 * ----- Parâmetros -----
 *
 * void *arg -> dados genéricos definidos pelo usuário, podem ser qualquer coisa, para ver onde esses
 * são definiddos procure a referência REF01, neste código
 *
 * const u8_t *dados -> são explicitamente os dados recebidos em forma de texto ASCII, é um buffer
 * contínuo de dados, deve ser lido da posição 0 até o comprimento indicado no parâmetro 'comprimento'
 *
 * u16_t comprimento -> é o tamanho dos dados recebidos pelo MQTT, delimita a leitura do Buffer 'dados'
 *
 * u8_t flags -> sinalizam bits de controle referentes a mensagem MQTT, raramente utilizados emprojetos
 * simples como é o caso
 *
 */
static void mqtt_dados_recebidos_cb(void *arg, const uint8_t *dados, uint16_t tamanho, uint8_t flags){
    printf("recebendo dados %.*s\n", tamanho, dados);

    // Só me interessa o conteúdo quando ele vem do tópico do LED.
    if (strcmp(topico_atual, TOPICO_LED) != 0) {
        return;
    }

    // O buffer de dados não vem terminado em nulo, então copio pra um espaço
    // próprio e fecho a string antes de tentar interpretar.
    char buffer[16];
    size_t n = tamanho < sizeof(buffer) - 1 ? tamanho : sizeof(buffer) - 1;
    memcpy(buffer, dados, n);
    buffer[n] = '\0';

    // Tira \r e \n do final, porque alguns clientes mandam a quebra de linha junto
    // e isso estragaria a validação do número.
    while (n > 0 && (buffer[n - 1] == '\r' || buffer[n - 1] == '\n')) {
        buffer[--n] = '\0';
    }

    // strtol me deixa saber se a string inteira era um número: se 'fim' parar no
    // terminador nulo, é porque não sobrou lixo depois do número.
    char *fim;
    long valor = strtol(buffer, &fim, 10);

    if (buffer[0] != '\0' && *fim == '\0' && valor > 0) {
        // Inteiro positivo válido -> vira o intervalo do piscar.
        intervalo_led_s = (int) valor;
        printf("intervalo do LED ajustado para %d s\n", intervalo_led_s);
    } else {
        // Zero, vazio ou qualquer coisa que não seja inteiro -> para tudo e apaga.
        intervalo_led_s = 0;
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, 0);
        printf("LED desligado (valor invalido ou zero)\n");
    }
}

/*
 * Callback (Evento/Interrupção) mqtt_recebendo_publicacao_cb, sinaliza em qual tópico os dados
 * serão recebidos/transmitidos.
 * ----- Parâmetros -----
 *
 * void *arg -> dados genéricos definidos pelo usuário, podem ser qualquer coisa, para ver onde esses
 * são definiddos procure a referência REF01, neste código
 *
 * const char *topico -> string terminada em 0, contendo o nome do tópico qu está transmitindo/recebendo
 * dados.
 *
 * u32_t tamanho -> tamanho da string 'tópico', utilizada apenas em situações de manipulação de strings
 * para evitar estouro de pilha.
 *
 */
static void mqtt_recebendo_publicacao_cb(void *arg, const char *topico, uint32_t tamanho){
    printf("recebendo mensagem no topico %s\n", topico);
    // Anoto o tópico pra usar quando os dados chegarem no callback seguinte.
    strncpy(topico_atual, topico, sizeof(topico_atual) - 1);
    topico_atual[sizeof(topico_atual) - 1] = '\0';
}

/*
 * Callback (Evento/Interrupção) mqtt_requisicao_cb, sinaliza as requisições de recepção/envio de dados via MQTT
 * serão recebidos/transmitidos.
 * ----- Parâmetros -----
 *
 * void *arg -> dados genéricos definidos pelo usuário, podem ser qualquer coisa, para ver onde esses
 * são definiddos procure a referência REF01, neste código
 *
 * err_t erro -> parâmetro responsável pela sinalização do status de secusso/erro da requisição
 */
static void mqtt_requisicao_cb(void *arg, err_t error){
    printf("recebendo requisição %d\n", error);
}

static bool connectado_com_sucesso = false;

/*
 * Callback (Evento/Interrupção) mqtt_conectado_cb, sinaliza o momento em que o broker ("servidor") MQTT
 * aceita a conexão cliente (placa).
 * ----- Parâmetros -----
 * mqtt_client_t *cliente -> Estrutura que representa o cliente (placa), que foi conectado ao servidor;
 *
 * void *arg -> dados genéricos definidos pelo usuário, podem ser qualquer coisa, para ver onde esses
 * são definiddos procure a referência REF01, neste código
 *
 * mqtt_connection_status_t status-> parâmetro que contém o status da conexão do MQTT.
 *
 */
static void mqtt_conectado_cb(mqtt_client_t *cliente, void *arg, mqtt_connection_status_t status) {
    printf("Cliente MQTT conectado com o status %d\n", status);
    if (status == MQTT_CONNECT_ACCEPTED) {
        printf("Conexão MQTT aceita\n");
        connectado_com_sucesso = true;

        // Assino o tópico do LED assim que a conexão é aceita. Como já estamos
        // dentro de um callback do lwIP, posso chamar mqtt_subscribe direto.
        mqtt_subscribe(cliente, TOPICO_LED, 0, mqtt_requisicao_cb, NULL);
    }
}



int main()
{
    stdio_init_all();
    board_init(); // inicializa a parte de placa do tinyusb (usada pelo botão)

    // Liga e configura o ADC pra ler o sensor de temperatura interno.
    adc_init();
    adc_set_temp_sensor_enabled(true);

    sleep_ms(5000);
    // Initialise the Wi-Fi chip
    if (cyw43_arch_init()) {
        printf("Wi-Fi init failed\n");
        return -1;
    }

    /*
     * Ligando o Wifi como cliente
    */
    cyw43_arch_enable_sta_mode();
    printf("Conectando ao Wifi\n");

    if(cyw43_arch_wifi_connect_timeout_ms("REDE", "SENHA", CYW43_AUTH_WPA2_AES_PSK, 30000)) {
        printf("Erro ao conectar ao wifi\n");
        return -1;
    } else {
        printf("Conectado!!!!\n");
        uint8_t *end_ip = (uint8_t*) &(cyw43_state.netif[0].ip_addr.addr);
        printf("Endereço IP: %d.%d.%d.%d\n", end_ip[0], end_ip[1], end_ip[2], end_ip[3]);
    }

    ip_addr_t end_mqtt;
    ip4addr_aton(END_MQTT, &end_mqtt);

    mqtt_cliente = mqtt_client_new();

    mqtt_set_inpub_callback(mqtt_cliente, &mqtt_recebendo_publicacao_cb, &mqtt_dados_recebidos_cb, NULL);

    err_t houve_erro = mqtt_client_connect(mqtt_cliente, &end_mqtt, 1883, &mqtt_conectado_cb, NULL, &info_cliente);

    if (houve_erro != ERR_OK){
        printf("Falha na requisião de conexão MQTT\n");
        return 1;
    }

    // Estado anterior do botão, pra detectar só a borda de subida a transição
    // de solto -> pressionado e não publicar várias vezes enquanto está apertado.
    bool botao_anterior = false;

    // Controle do piscar: lembro o próximo instante de alternar o LED e o estado
    // atual dele. Faço tudo sem travar o laço (sem sleep longo).
    absolute_time_t proximo_toggle = make_timeout_time_ms(0);
    bool led_aceso = false;

    while (true) {
        // ---- Botão: publica a temperatura a cada pressionamento ----
        bool botao_atual = board_button_read();
        if (botao_atual && !botao_anterior) {
            float temperatura = ler_temperatura_cpu();
            char payload[16];
            snprintf(payload, sizeof(payload), "%.2f", temperatura);
            printf("Publicando temperatura: %s C\n", payload);

            // mqtt_publish chamado fora do contexto lwIP precisa do begin/end
            // porque o build usa o modo threadsafe_background.
            cyw43_arch_lwip_begin();
            mqtt_publish(mqtt_cliente, TOPICO_TEMP, payload, strlen(payload),
                         0 /*qos*/, 0 /*retain*/, mqtt_requisicao_cb, NULL);
            cyw43_arch_lwip_end();
        }
        botao_anterior = botao_atual;

        // ---- LED: pisca conforme o intervalo recebido por MQTT ----
        if (intervalo_led_s > 0) {
            if (time_reached(proximo_toggle)) {
                led_aceso = !led_aceso;
                cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, led_aceso);
                proximo_toggle = make_timeout_time_ms(intervalo_led_s * 1000);
            }
        } else if (led_aceso) {
            // Intervalo zerado: garante que o LED fique apagado.
            led_aceso = false;
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, 0);
        }

        sleep_ms(10); // laço curto pra não perder o toque no botão
    }
}
