# Sensores do SIGUÁ — ESP32

Como ligar o ESP32 no sistema e como testar se o dado está realmente chegando.

## O que o sensor manda

Dois valores, a cada 30 minutos:

| Campo | O que é | Unidade |
|---|---|---|
| `nivel_cm` | altura da lâmina na calha Parshall | cm |
| `turbidez_ntu` | turbidez da água tratada | NTU |

O ESP32 **não** manda a vazão. Ele manda a altura em cm e o servidor converte
pela tabela da ETA (`monitoramento/vazao.py`). Se a tabela for corrigida, o
ESP32 não precisa ser reprogramado.

Ele também **não** manda o horário nem diz se a água está conforme — as duas
coisas são decididas pelo servidor. O ESP32 não tem relógio de bateria, e
deixar o aparelho declarar conformidade seria confiar numa informação que
qualquer um na rede poderia falsificar.

## Endereço e autenticação

```
POST http://<ip-ou-dominio>/monitoramento/api/sensor/
Content-Type: application/json
Authorization: Bearer <token-do-sensor>

{"nivel_cm": 45.0, "turbidez_ntu": 2.8}
```

O token fica em **Configurações › Token do sensor**, dentro do site. Sem o
cabeçalho `Authorization`, a resposta é **401** e a leitura é descartada.

Respostas possíveis:

| Código | Significa |
|---|---|
| 201 | gravado — o corpo traz `id`, `horario`, `vazao_ls` e `status_conformidade` |
| 400 | dado inválido (texto onde era número, por exemplo) |
| 401 | token ausente, errado ou regerado no site |

## Ligação (firmware v9)

| Componente | Pino do ESP32 | Observação |
|---|---|---|
| Válvula superior (entrada) | IO25 | via PC817C + TIP122, 12 V |
| Válvula inferior (saída) | IO26 | via PC817C + TIP122, 12 V |
| Boia superior | IO32 | LOW = cheio |
| Boia inferior | IO33 | LOW = vazio |
| Turbidez SEN0554 — azul (TX do sensor) | IO16 (RX2) | **direto, sem divisor** (o TX já é 3,3 V) |
| Turbidez SEN0554 — branco (RX do sensor) | IO17 (TX2) | |
| Turbidez SEN0554 — vermelho / preto | 5 V / GND | |
| Ultrassônico RCWL-1670 — Trig / Echo | IO18 / IO19 | alimentar com 3,3 V |

O SEN0554 conversa por serial a 9600 baud. Não use `pinMode` no IO16: isso
desliga a recepção da UART. O GND da fonte de 12 V precisa estar no GND da placa.

## Preparar o firmware

1. Copie `esp32_sigua/credenciais_exemplo.h` como `esp32_sigua/credenciais.h`.
2. Preencha rede, URL e token. (`credenciais.h` está no `.gitignore`.)
3. Em `esp32_sigua.ino`, meça e ajuste **`DISTANCIA_SENSOR_FUNDO_CM`**: é a
   distância do sensor até o fundo da calha, com a calha seca. Errar isso
   desloca toda a vazão.
4. Ajuste a calibração da turbidez (`VAL_LIMPA`, `NTU_LIMPA`, `VAL_SUJA`,
   `NTU_SUJA`) com pares medidos no mesmo dia no sensor e no HACH 2100Q.
   Os valores do arquivo são provisórios.
5. Na Arduino IDE: placa *ESP32 Dev Module*, e as bibliotecas `WiFi` e
   `HTTPClient` já vêm com o core do ESP32.

**Para testar, use o `MODO_TESTE`.** Com `#define MODO_TESTE true`, o repouso
cai para 10 s, a espera entre ciclos para 30 s e a turbidez usa 200 leituras.
Volte para `false` antes de instalar em campo (repouso de 5 min, ciclo de
30 min, 1000 leituras).

Para testar só a calha, sem válvulas nem turbidez, use `#define SOMENTE_CALHA true`.

## Ciclo de medição

1. **Enchendo:** abre a válvula superior até a boia superior ficar em "cheio"
   por 2 s seguidos.
2. **Repouso:** 5 min com a água parada.
3. **Leitura:** 1000 leituras do SEN0554 (média aparada, descarta 20% em cada
   ponta) e 15 do ultrassônico (mediana). Mostra um bloco de resultado com
   turbidez e vazão, uma linha `CSV;` e envia ao servidor.
4. **Esvaziando:** abre a válvula inferior; quando a boia inferior fica em
   "vazio" por 2 s, esvazia mais 10 s e fecha. Se a boia não avisar em 3 min,
   fecha mesmo assim.
5. **Aguardando:** 30 min até o próximo ciclo.

A turbidez só é enviada se a leitura for confiável (não saturada e com desvio
até 2). Caso contrário, vai só a lâmina, e o monitor serial avisa.

## Testar sem o hardware

`simular_sensor.py` faz a **mesma requisição** que o firmware faz. Serve para
provar que o site grava antes de você mexer no ESP32 — e depois, para isolar
o problema: se o simulador grava e o ESP32 não, o defeito está no ESP32 ou na
rede dele, não no site.

```bash
# uma leitura
python firmware/simular_sensor.py --token SEU_TOKEN

# doze leituras em sequência, como um dia de operação
python firmware/simular_sensor.py --token SEU_TOKEN --quantas 12 --intervalo 0

# valor exato, para conferir a conversão (45 cm tem que dar 170 L/s)
python firmware/simular_sensor.py --token SEU_TOKEN --nivel 45 --turbidez 2.8

# do ESP32 para um servidor na rede, informe a URL
python firmware/simular_sensor.py --token SEU_TOKEN \
    --url http://192.168.1.122:8000/monitoramento/api/sensor/
```

Antes de colocar o sistema em uso real, limpe os dados de teste para o
histórico oficial não começar sujo:

```bash
python firmware/simular_sensor.py --limpar
```

Apaga só as leituras com origem `sensor`; as do operador ficam.

## Rede

O ESP32 e o servidor **não precisam** estar na mesma rede — o ESP32 só precisa
alcançar o endereço. Na prática:

- **Servidor na máquina local (fase de teste):** os dois na mesma rede Wi-Fi.
  Use o IP da máquina, não `127.0.0.1` — para o ESP32, `127.0.0.1` é ele mesmo.
- **Servidor na nuvem:** qualquer rede com internet serve. Use a URL `https`.

O IP da máquina vem do DHCP e muda. Se o ESP32 apontar para um IP que mudou,
ele para de enviar sem erro aparente. Reserve um IP fixo para a máquina no
roteador antes de instalar em campo.

## Quando não chega nada

Confira na ordem:

1. **Monitor serial** (115200 baud). Ele imprime o JSON enviado e o código HTTP.
2. **HTTP 401** → token errado ou regerado no site. Pegue o atual em Configurações.
3. **Sem resposta / timeout** → IP errado, servidor desligado, ou firewall do
   Windows bloqueando a porta.
4. **"Ultrassonico sem leitura"** → o ultrassônico não recebeu retorno em 15 disparos.
   Verifique a fiação e se ele está apontado para a água, perpendicular à
   superfície.
5. **Chegou, mas a vazão parece errada** → confira `DISTANCIA_SENSOR_FUNDO_CM`.
   A tabela está em `monitoramento/vazao.py`: 45 cm tem que dar 170 L/s.

## Onde o dado aparece

- **Dashboard** — o card de vazão mostra os cm lidos e a vazão convertida. O
  anel de amostras conta **só o operador**, de propósito: a meta de 360 é a
  amostragem dele, e o sensor, a cada 30 min, entraria quatro vezes acima.
- **Relatório** — cada parâmetro mostra quantas amostras vieram do sensor e
  quantas do operador.
