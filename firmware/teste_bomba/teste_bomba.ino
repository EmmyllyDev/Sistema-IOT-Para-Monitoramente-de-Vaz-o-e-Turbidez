/*
 * SIGUA — teste só da BOMBA de esvaziamento
 *
 * Comandos no Serial Monitor (115200, "Nova linha"):
 *   l  -> liga a bomba
 *   d  -> desliga a bomba
 *   e  -> esvazia: liga até a boia inferior marcar vazio + 10 s
 *
 * Segurança: a bomba desliga sozinha depois de 3 min ligada
 * (bomba submersa rodando a seco esquenta).
 *
 * Pinos (os mesmos do esp32_sigua):
 *   IO26 -> bomba (via optoacoplador + TIP122)
 *   IO25 -> válvula de entrada (fica desligada o tempo todo)
 *   IO33 -> boia inferior (LOW = vazio)
 */

#define BOMBA           26   // troque aqui se a bomba estiver em outro pino
#define VALVULA_ENTRADA 25
#define BOIA_INFERIOR   33

const unsigned long LIMITE_LIGADA_MS = 180000UL;  // 3 min
const unsigned long EXTRA_APOS_VAZIO = 10000UL;   // 10 s depois da boia

bool ligada = false;
bool esvaziando = false;
unsigned long ligouEm = 0;
unsigned long vazioDesde = 0;

void ligar()    { digitalWrite(BOMBA, HIGH); ligada = true; ligouEm = millis(); Serial.println("[BOMBA] LIGADA"); }
void desligar() { digitalWrite(BOMBA, LOW);  ligada = false; esvaziando = false; vazioDesde = 0;
                  Serial.printf("[BOMBA] DESLIGADA (ficou %lu s ligada)\n", (millis() - ligouEm) / 1000); }

bool boiaVazia() { return digitalRead(BOIA_INFERIOR) == LOW; }

void setup() {
  Serial.begin(115200);
  pinMode(BOMBA, OUTPUT);           digitalWrite(BOMBA, LOW);
  pinMode(VALVULA_ENTRADA, OUTPUT); digitalWrite(VALVULA_ENTRADA, LOW);
  pinMode(BOIA_INFERIOR, INPUT_PULLUP);
  delay(500);
  Serial.println("\n=== Teste da bomba ===");
  Serial.println("l = liga | d = desliga | e = esvazia até a boia + 10 s");
  Serial.printf("Boia inferior agora: %s\n", boiaVazia() ? "VAZIO" : "com água");
}

void loop() {
  if (Serial.available()) {
    char c = Serial.read();
    if (c == 'l' && !ligada) ligar();
    else if (c == 'd' && ligada) desligar();
    else if (c == 'e' && !ligada) { esvaziando = true; ligar(); Serial.println("[BOMBA] Esvaziando..."); }
  }

  if (ligada) {
    // Modo esvaziar: boia vazia confirmada por 2 s, depois mais 10 s
    if (esvaziando) {
      if (boiaVazia()) {
        if (vazioDesde == 0) vazioDesde = millis();
        if (millis() - vazioDesde > 2000 + EXTRA_APOS_VAZIO) {
          Serial.println("[BOMBA] Boia marcou vazio e passaram os 10 s extras.");
          desligar();
        }
      } else {
        vazioDesde = 0;
      }
    }
    if (ligada && millis() - ligouEm > LIMITE_LIGADA_MS) {
      Serial.println("[BOMBA] Limite de 3 min atingido.");
      desligar();
    }
  }

  // Mostra a boia a cada 2 s enquanto a bomba está ligada
  static unsigned long ultimoAviso = 0;
  if (ligada && millis() - ultimoAviso > 2000) {
    ultimoAviso = millis();
    Serial.printf("  %lu s | boia inferior: %s\n", (millis() - ligouEm) / 1000, boiaVazia() ? "VAZIO" : "com água");
  }
}
