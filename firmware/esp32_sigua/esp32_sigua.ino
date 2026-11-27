// ═══════════════════════════════════════════════════════════
//  SIGUA — Sistema Completo v11
//  Turbidez (SEN0554) + Vazão (RCWL-1670) + Ciclo + Envio Wi-Fi
//  v10: fila offline. Cada leitura é gravada na memória do ESP32 (LittleFS)
//  com a hora em que foi medida e só sai da fila quando o servidor confirma.
//  Se a rede cair, as leituras acumulam e são enviadas quando ela voltar.
//  v11: rede própria "SIGUA-ETA" com página de status no celular
//  (http://192.168.4.1). Ao abrir a página, a hora do celular acerta o
//  relógio do ESP32. Histórico completo para baixar em CSV.
//  ESP32 | Serial Monitor: 115200 baud
// ═══════════════════════════════════════════════════════════
#include <WiFi.h>
#include <HTTPClient.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <time.h>
#include <WebServer.h>
#include <sys/time.h>
#include "credenciais.h"   // WIFI_SSID, WIFI_SENHA, SIGUA_URL, SIGUA_TOKEN

// ── MODO DE TESTE ──
// true: ciclo curto para validar tudo na bancada. Volte para false na ETA.
#define MODO_TESTE true

// ── SÓ A CALHA ──
// true: ignora válvulas, boias e turbidez; só lê o ultrassônico e envia a lâmina.
#define SOMENTE_CALHA false

// ── Liga/desliga a vazão no ciclo completo ──
const bool USAR_VAZAO = true;

// ── Pinos ────────────────────────────────────────────────
#define VALVULA_SUPERIOR 25
#define VALVULA_INFERIOR 26
#define BOIA_SUPERIOR    32   // LOW = cheio
#define BOIA_INFERIOR    33   // LOW = vazio
#define RX2              16   // SEN0554 fio azul (TX do sensor), direto
#define TX2              17   // SEN0554 fio branco (RX do sensor)
#define PINO_TRIG        18   // RCWL Trig
#define PINO_ECHO        19   // RCWL Echo (3,3V direto)

// ── Tempos ───────────────────────────────────────────────
const long TEMPO_REPOUSO_MS      = 300000L;   // 5 min (também no MODO_TESTE)
const long TEMPO_ENTRE_CICLOS_MS = MODO_TESTE ? 600000L : 1800000L;  // 30 min
const long INTERVALO_CALHA_MS    = MODO_TESTE ? 30000L : 1800000L;  // modo só-calha
const long TEMPO_ESVAZIAMENTO_MS = 10000;    // 10 s depois da boia indicar vazio
const long TEMPO_MAX_ESVAZIAR_MS = 180000;   // 3 min no máximo esvaziando
const long CONFIRMA_BOIA_MS      = 2000;     // boia estável por 2 s

// ── Turbidez: SEN0554 ────────────────────────────────────
const byte  CMD[5]       = {0x18, 0x05, 0x00, 0x01, 0x0D};
const long  N_TURB       = MODO_TESTE ? 200 : 1000;   // ~4 s / ~20 s
const int   DESCARTE_PCT = 20;
const float DESVIO_MAX   = 2.0;

// Calibração PROVISÓRIA — refazer na ETA com o HACH
const float VAL_LIMPA  = 135.1;
const float NTU_LIMPA  = 0.67;
const float VAL_SUJA   = 180.0;
const float NTU_SUJA   = 16.0;
const float LIMITE_NTU = 5.0;   // Portaria GM/MS 888/2021

// ── Vazão: calha Parshall ETA II ─────────────────────────
const float DISTANCIA_SENSOR_FUNDO_CM = 92.0;   // Altura da calha
const int   N_SONIC = 15;

const int N_TAB = 27;
const float lamina_tab[N_TAB] = {
  10.0, 15.0, 20.0, 22.5, 25.0, 27.5, 30.0, 32.5, 35.0,
  37.5, 40.0, 42.5, 45.0, 47.5, 50.0, 52.5, 55.0, 57.5,
  60.0, 62.5, 65.0, 67.5, 70.0, 72.5, 75.0, 77.5, 80.0
};
const float vazao_tab[N_TAB] = {
  10,  30,  50,  60,  70,  80,  90, 105, 115,
  130, 140, 155, 170, 185, 200, 215, 230, 250,
  265, 280, 295, 315, 330, 350, 370, 390, 410
};

// ── Fila offline ─────────────────────────────────────────
// Cada linha: epoch;boot;millis;turbidez;lamina  (-1 = não medido)
//  - epoch: hora real (s desde 1970) se o relógio já estava acertado, senão 0
//  - boot/millis: permitem descobrir a hora depois, se o relógio for
//    acertado sem o ESP32 ter reiniciado no meio
const char* ARQ_FILA         = "/fila.csv";
const int   FILA_MAX         = 3000;        // ~150 KB; acima disso descarta as mais antigas
const long  RETENTAR_FILA_MS = 300000L;     // tenta esvaziar a fila a cada 5 min
const char* FUSO             = "<-04>4";    // Cuiabá, UTC-4, sem horário de verão
uint32_t    boot_id          = 0;
unsigned long ultimo_retentar = 0;

// ── Rede própria e página no celular ─────────────────────
// Defina AP_SSID / AP_SENHA no credenciais.h para trocar (senha: 8+ caracteres).
#ifndef AP_SSID
#define AP_SSID  "SIGUA-ETA"
#endif
#ifndef AP_SENHA
#define AP_SENHA "daevg2026"
#endif
const char* ARQ_HIST = "/historico.csv";     // nunca é apagado pelo envio
WebServer servidor(80);
bool   hora_pelo_celular = false;
unsigned long falha_wifi_em = 0;             // evita insistir no Wi-Fi da ETA que não existe
const unsigned long ESPERA_APOS_FALHA_WIFI = 900000UL;   // 15 min

// Última leitura, para a página
String ult_horario = "-";
float  ult_valor = -1, ult_desvio = -1, ult_ntu = -1, ult_lamina = -1, ult_vazao = -1;
String ult_status = "sem leitura ainda";

// ── Máquina de estados ───────────────────────────────────
enum Estado { ENCHENDO, REPOUSO, LEITURA, ESVAZIANDO, AGUARDANDO };
Estado estado = ENCHENDO;

unsigned long inicio_repouso      = 0;
unsigned long inicio_esvaziamento = 0;
unsigned long inicio_extra        = 0;
unsigned long inicio_aguardo      = 0;
unsigned long ultimo_log_repouso  = 0;
unsigned long ultimo_log_aguardo  = 0;
unsigned long ultimo_debug        = 0;
unsigned long inicio_cheio        = 0;
unsigned long inicio_vazio        = 0;
bool esvaziando_extra             = false;
long ciclo                        = 0;

uint32_t hist[256];

// ═══════════════════════════════════════════════════════════
//  FILTRO DAS BOIAS
// ═══════════════════════════════════════════════════════════
bool confirmado(bool condicao, unsigned long &inicio) {
  if (condicao) {
    if (inicio == 0) inicio = millis();
    if (millis() - inicio >= CONFIRMA_BOIA_MS) { inicio = 0; return true; }
  } else {
    inicio = 0;
  }
  return false;
}

// ═══════════════════════════════════════════════════════════
//  TURBIDEZ (SEN0554)
// ═══════════════════════════════════════════════════════════
int lerTurbUma() {
  while (Serial2.available()) Serial2.read();
  Serial2.write(CMD, 5);

  byte resp[5];
  unsigned long t0 = millis();
  int n = 0;
  while (n < 5 && millis() - t0 < 200) {
    if (Serial2.available()) resp[n++] = Serial2.read();
  }
  if (n < 5) return -1;
  if (resp[0] != 0x18 || resp[4] != 0x0D) return -1;
  return resp[3];
}

float medirTurbidez(float &desvio, long &validas) {
  memset(hist, 0, sizeof(hist));
  validas = 0;
  unsigned long t0 = millis();

  for (long i = 0; i < N_TURB; i++) {
    int x = lerTurbUma();
    if (x >= 0) { hist[x]++; validas++; }
    delay(10);
    if ((i + 1) % 200 == 0) {
      Serial.print("  "); Serial.print(i + 1);
      Serial.print(" / "); Serial.print(N_TURB);
      Serial.print("  ("); Serial.print((millis() - t0) / 1000);
      Serial.println(" s)");
    }
  }
  if (validas < N_TURB / 2) return -1;

  long corte = validas * DESCARTE_PCT / 100;
  long ini = corte, fim = validas - corte;
  double soma = 0, soma2 = 0;
  long pos = 0, usados = 0;

  for (int v = 0; v < 256; v++) {
    for (uint32_t c = 0; c < hist[v]; c++, pos++) {
      if (pos >= ini && pos < fim) {
        soma  += v;
        soma2 += (double)v * v;
        usados++;
      }
    }
  }
  float media = soma / usados;
  desvio = sqrt(soma2 / usados - (double)media * media);
  return media;
}

float paraNTU(float v) {
  float ntu = NTU_LIMPA + (v - VAL_LIMPA) * (NTU_SUJA - NTU_LIMPA) / (VAL_SUJA - VAL_LIMPA);
  return ntu < 0 ? 0 : ntu;
}

// ═══════════════════════════════════════════════════════════
//  VAZÃO (RCWL-1670)
// ═══════════════════════════════════════════════════════════
float calcularVazao(float lamina) {
  if (lamina <= lamina_tab[0])       return vazao_tab[0];
  if (lamina >= lamina_tab[N_TAB-1]) return vazao_tab[N_TAB-1];
  for (int i = 0; i < N_TAB - 1; i++) {
    if (lamina < lamina_tab[i+1]) {
      float t = (lamina - lamina_tab[i]) / (lamina_tab[i+1] - lamina_tab[i]);
      return vazao_tab[i] + t * (vazao_tab[i+1] - vazao_tab[i]);
    }
  }
  return -1;
}

// Mediana de N_SONIC leituras. Retorna a distância em cm ou -1.
float medirDistancia(int &validas) {
  float v[N_SONIC];
  validas = 0;

  for (int i = 0; i < N_SONIC; i++) {
    digitalWrite(PINO_TRIG, LOW);
    delayMicroseconds(5);
    digitalWrite(PINO_TRIG, HIGH);
    delayMicroseconds(20);
    digitalWrite(PINO_TRIG, LOW);
    unsigned long dur = pulseIn(PINO_ECHO, HIGH, 60000);
    if (dur > 0 && dur < 35000) v[validas++] = dur / 58.0;
    delay(60);
  }
  if (validas == 0) return -1;

  for (int i = 1; i < validas; i++) {
    float k = v[i]; int j = i - 1;
    while (j >= 0 && v[j] > k) { v[j + 1] = v[j]; j--; }
    v[j + 1] = k;
  }
  return v[validas / 2];
}

// ═══════════════════════════════════════════════════════════
//  WI-FI E ENVIO PARA O SIGUA
// ═══════════════════════════════════════════════════════════
bool conectarWifi() {
  if (WiFi.status() == WL_CONNECTED) return true;
  // Na ETA não há Wi-Fi: depois de uma falha, só tenta de novo em 15 min.
  // Cada tentativa troca o canal do rádio e derruba o celular da página.
  if (falha_wifi_em && millis() - falha_wifi_em < ESPERA_APOS_FALHA_WIFI) return false;

  Serial.print("[WIFI] Conectando em ");
  Serial.print(WIFI_SSID);
  WiFi.mode(WIFI_AP_STA);   // mantém a rede SIGUA-ETA no ar
  WiFi.begin(WIFI_SSID, WIFI_SENHA);

  unsigned long limite = millis() + 10000UL;
  while (WiFi.status() != WL_CONNECTED && millis() < limite) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[WIFI] Sem Wi-Fi. Leituras ficam guardadas; nova tentativa em 15 min.");
    WiFi.disconnect(false, false);   // para de procurar; a rede SIGUA-ETA continua
    falha_wifi_em = millis();
    return false;
  }
  falha_wifi_em = 0;
  Serial.print("[WIFI] Conectado. IP do ESP32: ");
  Serial.println(WiFi.localIP());
  return true;
}

// ── Relógio ──────────────────────────────────────────────
bool relogioOk() { return time(nullptr) > 1700000000; }   // depois de 2023 = acertado

void acertarRelogio() {
  configTzTime(FUSO, "a.st1.ntp.br", "pool.ntp.org");
  unsigned long limite = millis() + 10000UL;
  while (!relogioOk() && millis() < limite) delay(200);
  if (relogioOk()) {
    struct tm t; time_t agora = time(nullptr); localtime_r(&agora, &t);
    Serial.printf("[HORA] Relogio acertado: %02d/%02d/%04d %02d:%02d\n",
                  t.tm_mday, t.tm_mon + 1, t.tm_year + 1900, t.tm_hour, t.tm_min);
  } else {
    Serial.println("[HORA] Sem NTP por enquanto; leituras guardam o tempo relativo.");
  }
}

// "2026-11-26T18:30:00-04:00", ou "" se não der para saber a hora
String horarioISO(uint32_t epoch, uint32_t boot, uint32_t ms) {
  if (epoch == 0) {
    // Medida sem relógio: só dá para converter se foi neste mesmo boot
    if (boot != boot_id || !relogioOk()) return "";
    epoch = time(nullptr) - (millis() - ms) / 1000;
  }
  time_t t = epoch; struct tm lt; localtime_r(&t, &lt);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S-04:00", &lt);
  return String(buf);
}

// ── Fila em LittleFS ─────────────────────────────────────
int contarFila() {
  File f = LittleFS.open(ARQ_FILA, "r");
  if (!f) return 0;
  int n = 0;
  while (f.available()) { if (f.read() == '\n') n++; }
  f.close();
  return n;
}

void enfileirar(float turbidez, float lamina) {
  if (turbidez < 0 && lamina < 0) {
    Serial.println("[FILA] Nada medido neste ciclo; nada a guardar.");
    return;
  }
  uint32_t epoch = relogioOk() ? (uint32_t)time(nullptr) : 0;

  // Fila cheia: descarta a linha mais antiga para não lotar a memória
  if (contarFila() >= FILA_MAX) {
    File in = LittleFS.open(ARQ_FILA, "r");
    File out = LittleFS.open("/fila.tmp", "w");
    in.readStringUntil('\n');                       // pula a mais antiga
    while (in.available()) out.write(in.read());
    in.close(); out.close();
    LittleFS.remove(ARQ_FILA); LittleFS.rename("/fila.tmp", ARQ_FILA);
    Serial.println("[FILA] Cheia: descartei a leitura mais antiga.");
  }

  File f = LittleFS.open(ARQ_FILA, "a");
  f.printf("%lu;%lu;%lu;%.2f;%.2f\n", (unsigned long)epoch, (unsigned long)boot_id,
           (unsigned long)millis(), turbidez, lamina);
  f.close();

  // Histórico para baixar na página (não sai quando a leitura é enviada)
  bool novo = !LittleFS.exists(ARQ_HIST);
  File h = LittleFS.open(ARQ_HIST, "a");
  if (novo) h.println("horario;boot;segundos_desde_boot;valor_bruto;desvio;turbidez_ntu;lamina_cm;vazao_ls;status");
  String iso = horarioISO(epoch, boot_id, millis());
  h.printf("%s;%lu;%lu;%.2f;%.2f;%.2f;%.1f;%.1f;%s\n", iso.length() ? iso.c_str() : "sem hora",
           (unsigned long)boot_id, (unsigned long)(millis() / 1000), ult_valor, ult_desvio,
           ult_ntu, lamina, ult_vazao, ult_status.c_str());
  h.close();
  Serial.printf("[FILA] Leitura guardada. Na fila: %d\n", contarFila());
}

// Envia UMA linha da fila. 1 = gravada (ou já existia), 0 = tentar de novo depois,
// -1 = servidor recusou o dado (descartar para não travar a fila)
int enviarLinha(const String& linha) {
  uint32_t epoch, boot, ms; float turb, lam;
  if (sscanf(linha.c_str(), "%lu;%lu;%lu;%f;%f", (unsigned long*)&epoch,
             (unsigned long*)&boot, (unsigned long*)&ms, &turb, &lam) != 5) return -1;

  String corpo = "{";
  bool primeiro = true;
  if (turb >= 0) { corpo += "\"turbidez_ntu\":" + String(turb, 2); primeiro = false; }
  if (lam  >= 0) { if (!primeiro) corpo += ","; corpo += "\"nivel_cm\":" + String(lam, 2); primeiro = false; }
  String h = horarioISO(epoch, boot, ms);
  if (h.length()) { corpo += ",\"horario\":\"" + h + "\""; }
  corpo += "}";

  HTTPClient http;
  http.begin(SIGUA_URL);
  http.addHeader("Content-Type", "application/json");
  // Sem este cabeçalho o servidor responde 401 e descarta a leitura.
    http.addHeader("Authorization", String("Bearer ") + SIGUA_TOKEN);
  http.setTimeout(15000);

  Serial.print("[SIGUA] Enviando: ");
  Serial.println(corpo);
  int codigo = http.POST(corpo);
  String resposta = http.getString();
  http.end();
  Serial.printf("[SIGUA] HTTP %d -> %s\n", codigo, resposta.c_str());

  if (codigo == 201 || codigo == 200) return 1;    // 200 = já estava gravada
  if (codigo == 400) {
    Serial.println("[SIGUA] Servidor recusou os dados; descartei esta leitura.");
    return -1;
  }
  if (codigo == 401) {
      Serial.println("[SIGUA] Token recusado. Veja SIGUA_TOKEN em credenciais.h.");
  }
  return 0;   // -1 (sem conexão), 401, 500...: fica na fila
}

// Envia a fila da mais antiga para a mais nova e para na primeira falha.
void descarregarFila() {
  int pendentes = contarFila();
  if (pendentes == 0) return;
  if (!conectarWifi()) {
    Serial.printf("[FILA] Sem Wi-Fi. %d leitura(s) guardada(s) para depois.\n", pendentes);
    return;
  }
  if (!relogioOk()) acertarRelogio();

  File in = LittleFS.open(ARQ_FILA, "r");
  File resto = LittleFS.open("/fila.tmp", "w");
  int enviadas = 0;
  bool parar = false;
  while (in.available()) {
    String linha = in.readStringUntil('\n');
    if (linha.length() < 5) continue;
    if (!parar) {
      int r = enviarLinha(linha);
      if (r != 0) { if (r == 1) enviadas++; continue; }   // sai da fila
      parar = true;                                      // falhou: guarda o resto
    }
    resto.println(linha);
  }
  in.close(); resto.close();
  LittleFS.remove(ARQ_FILA);
  LittleFS.rename("/fila.tmp", ARQ_FILA);

  int falta = contarFila();
  Serial.printf("[FILA] Enviadas: %d | Ainda na fila: %d\n", enviadas, falta);
}

// ═══════════════════════════════════════════════════════════
//  RESULTADO ÚNICO: mede turbidez + vazão, mostra e envia
// ═══════════════════════════════════════════════════════════
void medirMostrarEnviar() {
  ciclo++;

  // Turbidez
  Serial.print("[LEITURA] Ciclo "); Serial.print(ciclo);
  Serial.print(" - turbidez ("); Serial.print(N_TURB); Serial.println(" leituras)");
  float desvio = 0; long validasT = 0;
  float valor = medirTurbidez(desvio, validasT);
  float ntu   = (valor >= 0) ? paraNTU(valor) : -1;

  // Só envia turbidez confiável
  bool turb_ok = (valor >= 0 && valor < 250 && desvio <= DESVIO_MAX);

  // Vazão, medida agora (nada de valor antigo)
  float dist = -1, lamina = -1, vazao = -1;
  int validasS = 0;
  if (USAR_VAZAO) {
    Serial.println("[LEITURA] Vazao...");
    dist = medirDistancia(validasS);
    if (dist >= 0) {
      lamina = DISTANCIA_SENSOR_FUNDO_CM - dist;
      vazao  = calcularVazao(lamina);
    }
  }

  // Bloco de resultado
  Serial.println("============ RESULTADO ============");
  Serial.print("Ciclo: "); Serial.println(ciclo);

  Serial.println("- Turbidez -");
  if (valor < 0) {
    Serial.println("  Falha: sensor sem resposta");
  } else {
    Serial.print("  Valor:  "); Serial.print(valor, 2);
    Serial.print("  (+/-");     Serial.print(desvio, 2); Serial.println(")");
    Serial.print("  NTU:    "); Serial.print(ntu, 2);
    Serial.println("  (calibracao provisoria)");
    Serial.print("  Status: ");
    if (valor >= 250)             Serial.println("SATURADO (nao enviado)");
    else if (desvio > DESVIO_MAX) Serial.println("INSTAVEL (nao enviado)");
    else if (ntu <= LIMITE_NTU)   Serial.println("DENTRO DO LIMITE (Portaria 888/2021)");
    else                          Serial.println("ACIMA DO LIMITE - ALERTA!");
  }

  Serial.println("- Vazao -");
  if (!USAR_VAZAO) {
    Serial.println("  Desligada (USAR_VAZAO = false)");
  } else if (dist < 0) {
    Serial.println("  Falha: ultrassonico sem leitura");
  } else {
    Serial.print("  Distancia: "); Serial.print(dist, 1);   Serial.println(" cm");
    Serial.print("  Lamina:    "); Serial.print(lamina, 1); Serial.println(" cm");
    Serial.print("  Vazao:     "); Serial.print(vazao, 1);  Serial.println(" L/s");
    if (lamina < lamina_tab[0] || lamina > lamina_tab[N_TAB-1])
      Serial.println("  Aviso: lamina fora da tabela (confira DISTANCIA_SENSOR_FUNDO_CM)");
  }
  Serial.println("===================================");

  // Linha CSV
  Serial.print("CSV;");
  Serial.print(ciclo);           Serial.print(";");
  Serial.print(millis() / 1000); Serial.print(";");
  Serial.print(valor, 2);        Serial.print(";");
  Serial.print(desvio, 2);       Serial.print(";");
  Serial.print(ntu, 2);          Serial.print(";");
  Serial.print(dist, 1);         Serial.print(";");
  Serial.print(lamina, 1);       Serial.print(";");
  Serial.println(vazao, 1);

  // Última leitura, para a página do celular
  ult_valor = valor; ult_desvio = desvio; ult_ntu = ntu;
  ult_lamina = lamina; ult_vazao = vazao;
  if (valor < 0)                ult_status = "turbidez sem resposta";
  else if (valor >= 250)        ult_status = "saturado";
  else if (desvio > DESVIO_MAX) ult_status = "instavel";
  else if (ntu <= LIMITE_NTU)   ult_status = "dentro do limite";
  else                          ult_status = "acima do limite";
  if (relogioOk()) {
    time_t agora = time(nullptr); struct tm t; localtime_r(&agora, &t);
    char b[20]; strftime(b, sizeof(b), "%d/%m %H:%M", &t); ult_horario = b;
  } else {
    ult_horario = "sem hora (abra a pagina para acertar)";
  }

  // Guarda na fila e tenta enviar. A vazão oficial é calculada no servidor
  // a partir do nivel_cm.
  enfileirar(turb_ok ? ntu : -1, (lamina >= 0) ? lamina : -1);
  descarregarFila();
}


// ═══════════════════════════════════════════════════════════
//  PÁGINA NO CELULAR (rede SIGUA-ETA, http://192.168.4.1)
// ═══════════════════════════════════════════════════════════
const char PAGINA[] PROGMEM = R"HTML(<!doctype html><html lang="pt-BR"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>SIGUA ETA</title><style>
body{margin:0;font-family:system-ui,sans-serif;background:#01142e;color:#eaf6f8}
main{max-width:480px;margin:auto;padding:16px}
h1{font-size:1.25rem;font-weight:500;margin:4px 0 16px}
.c{background:#011c40;border:1px solid rgba(167,235,242,.12);border-radius:14px;padding:16px;margin-bottom:12px}
.k{font-size:.8rem;color:#a3c0ca}.v{font-size:1.9rem;font-weight:500;margin-top:6px}
.v small{font-size:.8rem;color:#7b98a5;margin-left:4px}
.g{display:grid;grid-template-columns:1fr 1fr;gap:12px}
.m{font-family:ui-monospace,monospace;font-size:.78rem;color:#7b98a5;margin-top:6px}
.ok{color:#4cc38a}.bad{color:#f07a7d}
a.b{display:block;text-align:center;padding:12px;border-radius:10px;background:#54acbf;color:#011c40;text-decoration:none;font-weight:500}
</style></head><body><main>
<h1>SIGUA &middot; ETA J&uacute;lio Campos</h1>
<div class="c"><div class="k">Rel&oacute;gio do ESP32</div><div class="v" id="hora">-</div><div class="m" id="horaNota"></div></div>
<div class="g">
<div class="c"><div class="k">Turbidez</div><div class="v" id="ntu">-</div><div class="m" id="st"></div></div>
<div class="c"><div class="k">Vaz&atilde;o</div><div class="v" id="vaz">-</div><div class="m" id="lam"></div></div>
</div>
<div class="c"><div class="k">&Uacute;ltima leitura</div><div class="m" id="ult"></div>
<div class="k" style="margin-top:12px">Agora</div><div class="m" id="fase"></div>
<div class="k" style="margin-top:12px">Guardadas</div><div class="m" id="fila"></div></div>
<a class="b" href="/historico.csv">Baixar hist&oacute;rico (CSV)</a>
</main><script>
function f(x,n){return x<0?'-':x.toFixed(n).replace('.',',')}
async function acertar(){try{await fetch('/hora?t='+Date.now())}catch(e){}}
async function atualizar(){
 try{const d=await (await fetch('/status')).json();
  document.getElementById('hora').textContent=d.hora;
  document.getElementById('horaNota').textContent=d.hora_fonte;
  document.getElementById('ntu').innerHTML=f(d.ntu,2)+'<small>NTU</small>';
  const st=document.getElementById('st');st.textContent=d.status;
  st.className='m '+(d.status=='dentro do limite'?'ok':(d.status=='acima do limite'?'bad':''));
  document.getElementById('vaz').innerHTML=f(d.vazao,1)+'<small>L/s</small>';
  document.getElementById('lam').textContent='lâmina '+f(d.lamina,1)+' cm';
  document.getElementById('ult').textContent=d.ultima+' · ciclo '+d.ciclo+' · bruto '+f(d.valor,1)+' ±'+f(d.desvio,2);
  document.getElementById('fase').textContent=d.fase;
  document.getElementById('fila').textContent=d.historico+' no histórico · '+d.fila+' aguardando envio ao SIGUA';
 }catch(e){}
}
acertar().then(atualizar);setInterval(atualizar,5000);
</script></body></html>)HTML";

const char* nomeFase() {
  switch (estado) {
    case ENCHENDO:   return "enchendo a caixa";
    case REPOUSO:    return "repouso da amostra";
    case LEITURA:    return "medindo";
    case ESVAZIANDO: return "esvaziando";
    case AGUARDANDO: return "aguardando o proximo ciclo";
  }
  return "-";
}

int contarLinhas(const char* arq) {
  File f = LittleFS.open(arq, "r");
  if (!f) return 0;
  int n = 0;
  while (f.available()) { if (f.read() == '\n') n++; }
  f.close();
  return n;
}

void paginaInicial() { servidor.send_P(200, "text/html; charset=utf-8", PAGINA); }

// /hora?t=<milissegundos desde 1970, do celular>
void acertarPeloCelular() {
  if (!servidor.hasArg("t")) { servidor.send(400, "text/plain", "falta t"); return; }
  double ms = servidor.arg("t").toDouble();
  time_t celular = (time_t)(ms / 1000.0);
  if (celular < 1700000000) { servidor.send(400, "text/plain", "hora invalida"); return; }
  // Só acerta se não houver hora ou se ela estiver mais de 1 min diferente
  if (!relogioOk() || labs((long)(celular - time(nullptr))) > 60) {
    struct timeval tv = { celular, 0 };
    settimeofday(&tv, nullptr);
    hora_pelo_celular = true;
    Serial.println("[HORA] Relogio acertado pelo celular.");
  }
  servidor.send(200, "text/plain", "ok");
}

void statusJSON() {
  String hora = "sem hora", fonte = "abra esta pagina para acertar";
  if (relogioOk()) {
    time_t agora = time(nullptr); struct tm t; localtime_r(&agora, &t);
    char b[24]; strftime(b, sizeof(b), "%d/%m/%Y %H:%M:%S", &t); hora = b;
    fonte = hora_pelo_celular ? "acertado pelo celular" : "acertado pela internet";
  }
  String j = "{";
  j += "\"hora\":\"" + hora + "\",\"hora_fonte\":\"" + fonte + "\",";
  j += "\"ntu\":" + String(ult_ntu, 2) + ",\"valor\":" + String(ult_valor, 2) + ",";
  j += "\"desvio\":" + String(ult_desvio, 2) + ",\"lamina\":" + String(ult_lamina, 1) + ",";
  j += "\"vazao\":" + String(ult_vazao, 1) + ",\"status\":\"" + ult_status + "\",";
  j += "\"ultima\":\"" + ult_horario + "\",\"ciclo\":" + String(ciclo) + ",";
  j += "\"fase\":\"" + String(nomeFase()) + "\",";
  j += "\"fila\":" + String(contarFila()) + ",\"historico\":" + String(max(0, contarLinhas(ARQ_HIST) - 1));
  j += "}";
  servidor.send(200, "application/json", j);
}

void baixarHistorico() {
  File f = LittleFS.open(ARQ_HIST, "r");
  if (!f) { servidor.send(404, "text/plain", "Ainda nao ha leituras."); return; }
  servidor.sendHeader("Content-Disposition", "attachment; filename=sigua_eta.csv");
  servidor.streamFile(f, "text/csv");
  f.close();
}

void iniciarPagina() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID, AP_SENHA);
  servidor.on("/", paginaInicial);
  servidor.on("/status", statusJSON);
  servidor.on("/hora", acertarPeloCelular);
  servidor.on("/historico.csv", baixarHistorico);
  servidor.begin();
  Serial.print("[PAGINA] Rede: "); Serial.print(AP_SSID);
  Serial.print(" | senha: "); Serial.print(AP_SENHA);
  Serial.print(" | abra http://"); Serial.println(WiFi.softAPIP());
}

// ═══════════════════════════════════════════════════════════
void setup() {
  Serial.begin(115200);
  Serial2.begin(9600, SERIAL_8N1, RX2, TX2);

  pinMode(VALVULA_SUPERIOR, OUTPUT);
  pinMode(VALVULA_INFERIOR, OUTPUT);
  digitalWrite(VALVULA_SUPERIOR, LOW);
  digitalWrite(VALVULA_INFERIOR, LOW);

  pinMode(BOIA_SUPERIOR, INPUT_PULLUP);
  pinMode(BOIA_INFERIOR, INPUT_PULLUP);
  pinMode(PINO_TRIG, OUTPUT);
  pinMode(PINO_ECHO, INPUT);
  digitalWrite(PINO_TRIG, LOW);

  delay(500);
  Serial.println("\n=== SIGUA v11 - Sistema Iniciado ===");

  // Memória da fila offline (formata na primeira vez)
  if (!LittleFS.begin(true)) Serial.println("[FILA] ERRO ao montar a memoria (LittleFS)!");

  // Número deste boot: separa leituras sem hora de antes/depois de reiniciar
  Preferences pref;
  pref.begin("sigua", false);
  boot_id = pref.getUInt("boot", 0) + 1;
  pref.putUInt("boot", boot_id);
  pref.end();

  // Fuso de Cuiabá mesmo sem internet (a hora pode vir do celular)
  setenv("TZ", FUSO, 1); tzset();
  iniciarPagina();
  if (MODO_TESTE) Serial.println("*** MODO_TESTE ligado: ciclo curto. Desligue antes de instalar. ***");
  Serial.println("CSV: ciclo;tempo_s;valor;desvio;ntu;dist_cm;lamina_cm;vazao_ls");

  if (conectarWifi()) acertarRelogio();
  Serial.printf("[FILA] Leituras pendentes da ultima vez: %d\n", contarFila());
  descarregarFila();

  if (SOMENTE_CALHA) {
    Serial.println("*** SOMENTE_CALHA: valvulas fechadas, turbidez desligada. ***");
    Serial.print("*** Distancia sensor->fundo: ");
    Serial.print(DISTANCIA_SENSOR_FUNDO_CM, 1);
    Serial.println(" cm ***");
    Serial.print("*** Enviando a cada ");
    Serial.print(INTERVALO_CALHA_MS / 1000);
    Serial.println(" s ***");
    return;
  }

  // Lê a boia superior por 1 s para decidir o estado inicial
  int contLow = 0;
  for (int i = 0; i < 20; i++) {
    if (digitalRead(BOIA_SUPERIOR) == LOW) contLow++;
    delay(50);
  }
  bool cheio = (contLow >= 15);

  Serial.print("Boia SUP (32): "); Serial.println(cheio ? "cheio" : "vazio");
  Serial.print("Boia INF (33): ");
  Serial.println(digitalRead(BOIA_INFERIOR) == LOW ? "vazio" : "cheio");

  if (!cheio) {
    Serial.println("[ENCHENDO] Vazio! Abrindo valvula superior...");
    digitalWrite(VALVULA_SUPERIOR, HIGH);
    estado = ENCHENDO;
  } else {
    Serial.println("[REPOUSO] Cheio! Aguardando repouso...");
    inicio_repouso     = millis();
    ultimo_log_repouso = millis();
    estado = REPOUSO;
  }
}

void loop() {
  servidor.handleClient();

  // ── Modo só-calha: mede a lâmina e envia, sem o ciclo ──
  if (SOMENTE_CALHA) {
    static unsigned long proximo_envio = 0;
    // Subtração em vez de "millis() >= alvo": continua certo quando o
    // contador dá a volta, a cada ~49 dias.
    if ((long)(millis() - proximo_envio) >= 0) {
      int validas;
      float dist = medirDistancia(validas);
      if (dist < 0) {
        Serial.println("[CALHA] Sem leitura; nao enviei.");
      } else {
        float lamina = DISTANCIA_SENSOR_FUNDO_CM - dist;
        Serial.print("[CALHA] Dist: ");  Serial.print(dist, 1);
        Serial.print(" cm | Lamina: "); Serial.print(lamina, 1);
        Serial.print(" cm | Vazao: ");  Serial.print(calcularVazao(lamina), 1);
        Serial.println(" L/s");
        enfileirar(-1, lamina);
        descarregarFila();
      }
      proximo_envio = millis() + INTERVALO_CALHA_MS;
    }
    return;
  }

  switch (estado) {

    // ── 1. ENCHENDO: boia SUP LOW estável por 2 s = cheio ──
    case ENCHENDO:
      if (confirmado(digitalRead(BOIA_SUPERIOR) == LOW, inicio_cheio)) {
        digitalWrite(VALVULA_SUPERIOR, LOW);
        inicio_repouso     = millis();
        ultimo_log_repouso = millis();
        estado = REPOUSO;
        Serial.println("[REPOUSO] Nivel maximo confirmado! Aguardando...");
      }
      break;

    // ── 2. REPOUSO ──
    case REPOUSO:
      if (millis() - ultimo_log_repouso >= (MODO_TESTE ? 5000UL : 60000UL)) {
        Serial.print("[REPOUSO] ");
        Serial.print((millis() - inicio_repouso) / 1000);
        Serial.println(" s");
        ultimo_log_repouso = millis();
      }
      if (millis() - inicio_repouso >= (unsigned long)TEMPO_REPOUSO_MS) {
        estado = LEITURA;
      }
      break;

    // ── 3. LEITURA: turbidez + vazão + envio ──
    case LEITURA:
      medirMostrarEnviar();

      digitalWrite(VALVULA_INFERIOR, HIGH);
      inicio_esvaziamento = millis();
      esvaziando_extra    = false;
      inicio_vazio        = 0;
      estado = ESVAZIANDO;
      Serial.println("[ESVAZIANDO] Valvula inferior aberta...");
      break;

    // ── 4. ESVAZIANDO: boia INF LOW estável = vazio → +10 s ──
    case ESVAZIANDO:
      if (millis() - ultimo_debug >= 1000) {
        Serial.print("[ESVAZIANDO] Boia INF: ");
        Serial.println(digitalRead(BOIA_INFERIOR) == LOW ? "vazio" : "tem agua");
        ultimo_debug = millis();
      }

      if (!esvaziando_extra) {
        if (confirmado(digitalRead(BOIA_INFERIOR) == LOW, inicio_vazio)) {
          esvaziando_extra = true;
          inicio_extra     = millis();
          Serial.println("[ESVAZIANDO] Nivel baixo confirmado - esvaziando mais 10 s...");
        } else if (millis() - inicio_esvaziamento >= (unsigned long)TEMPO_MAX_ESVAZIAR_MS) {
          esvaziando_extra = true;
          inicio_extra     = millis() - TEMPO_ESVAZIAMENTO_MS;   // fecha já
          Serial.println("[ESVAZIANDO] ! Tempo maximo atingido - boia nao indicou vazio");
        }
      } else if (millis() - inicio_extra >= (unsigned long)TEMPO_ESVAZIAMENTO_MS) {
        digitalWrite(VALVULA_INFERIOR, LOW);
        esvaziando_extra   = false;
        inicio_aguardo     = millis();
        ultimo_log_aguardo = millis();
        estado = AGUARDANDO;
        Serial.print("[AGUARDANDO] Ciclo completo! Proximo em ");
        Serial.print(TEMPO_ENTRE_CICLOS_MS / 1000);
        Serial.println(" s.\n");
      }
      break;

    // ── 5. AGUARDANDO ──
    case AGUARDANDO:
      // Rede voltou? Tenta esvaziar a fila a cada 5 min enquanto espera.
      if (millis() - ultimo_retentar >= (unsigned long)RETENTAR_FILA_MS) {
        ultimo_retentar = millis();
        if (contarFila() > 0) descarregarFila();
      }
      if (millis() - ultimo_log_aguardo >= (MODO_TESTE ? 10000UL : 300000UL)) {
        Serial.print("[AGUARDANDO] Faltam ");
        Serial.print((TEMPO_ENTRE_CICLOS_MS - (long)(millis() - inicio_aguardo)) / 1000);
        Serial.println(" s");
        ultimo_log_aguardo = millis();
      }
      if (millis() - inicio_aguardo >= (unsigned long)TEMPO_ENTRE_CICLOS_MS) {
        inicio_cheio = 0;
        estado = ENCHENDO;
        digitalWrite(VALVULA_SUPERIOR, HIGH);
        Serial.println("[ENCHENDO] Novo ciclo iniciado!\n");
      }
      break;
  }
}
