/*
 * SIGUA — teste do SEN0554 com a caixa VAZIA
 *
 * Lê o sensor de turbidez a cada 5 s sem encher nem esvaziar a caixa.
 * Serve para saber quanto o sensor marca só com ar e as paredes do
 * recipiente: esse valor ajuda a detectar "caixa vazia" e a conferir
 * a calibração.
 *
 * Ligações (as mesmas do esp32_sigua):
 *   SEN0554 TX (fio azul)   -> IO16 (RX2)
 *   SEN0554 RX (fio branco) -> IO17 (TX2)
 *   SEN0554 VCC -> 5V   |   GND -> GND
 *
 * Serial Monitor: 115200.
 * Cubra a caixa durante o teste: luz ambiente muda a leitura.
 */

#define RX2 16
#define TX2 17
#define VALVULA_ENTRADA 25
#define VALVULA_SAIDA   26

const int    N_AMOSTRAS = 1000;   // igual ao firmware principal
const float  CORTE      = 0.20;   // descarta 20% de cada ponta (média aparada)
const uint8_t CMD[5] = {0x18, 0x05, 0x00, 0x01, 0x0D};

// Uma leitura bruta (0–255). Devolve -1 se não houver resposta válida.
int lerUma() {
  while (Serial2.available()) Serial2.read();   // limpa lixo antigo
  Serial2.write(CMD, 5);

  uint8_t r[5];
  int n = 0;
  unsigned long t0 = millis();
  while (n < 5 && millis() - t0 < 100) {
    if (Serial2.available()) r[n++] = Serial2.read();
  }
  if (n < 5 || r[0] != 0x18 || r[4] != 0x0D) return -1;
  return r[3];
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(9600, SERIAL_8N1, RX2, TX2);   // não chamar pinMode(16) depois disto

  // Válvulas desligadas o teste inteiro
  pinMode(VALVULA_ENTRADA, OUTPUT); digitalWrite(VALVULA_ENTRADA, LOW);
  pinMode(VALVULA_SAIDA,   OUTPUT); digitalWrite(VALVULA_SAIDA,   LOW);

  delay(1000);
  Serial.println();
  Serial.println("=== Teste SEN0554 com a caixa VAZIA ===");
  Serial.println("Cubra a caixa. Uma leitura a cada 5 s.");
  Serial.println("bruto_ultimo; media_aparada; desvio; minimo; maximo; falhas");
}

void loop() {
  static uint16_t hist[256];
  memset(hist, 0, sizeof(hist));

  int validas = 0, falhas = 0, ultimo = -1;
  for (int i = 0; i < N_AMOSTRAS; i++) {
    int v = lerUma();
    if (v < 0) { falhas++; continue; }
    hist[v]++; validas++; ultimo = v;
  }

  if (validas == 0) {
    Serial.println("Sem resposta do sensor. Confira TX/RX (azul no IO16, branco no IO17) e os 5V.");
    delay(5000);
    return;
  }

  // Média aparada e desvio pelo histograma (mesmo método do firmware principal)
  int corte = (int)(validas * CORTE);
  int pular = corte, usar = validas - 2 * corte;
  double soma = 0, soma2 = 0;
  int contados = 0, minimo = -1, maximo = 0;
  for (int v = 0; v < 256; v++) {
    if (hist[v] == 0) continue;
    if (minimo < 0) minimo = v;
    maximo = v;
    int c = hist[v];
    int tira = min(c, pular); pular -= tira; c -= tira;
    int pega = min(c, usar - contados);
    if (pega > 0) { soma += (double)v * pega; soma2 += (double)v * v * pega; contados += pega; }
  }
  double media = soma / contados;
  double desvio = sqrt(max(0.0, soma2 / contados - media * media));

  Serial.printf("%d; %.1f; %.2f; %d; %d; %d", ultimo, media, desvio, minimo, maximo, falhas);
  if (maximo >= 250) Serial.print("   <- SATURADO");
  Serial.println();

  delay(5000);
}
