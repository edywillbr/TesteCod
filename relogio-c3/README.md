# Relógio da luminária — ESP32-C3 + e-paper

Placa **ESP32-C3 Mini com telinha OLED de 0,42"** e display **e-paper WeAct 1.54"** (200×200).

O e-paper mostra a saudação ("Bom dia, Nome!"), a hora, a data, o clima, a umidade, a previsão
de amanhã e depois, o alarme e o nível da luz. A telinha OLED da placa mostra o endereço da
página de ajustes.

Os ajustes ficam numa **página web** (o e-paper não tem toque): Wi-Fi, nome, alarme (horário
e dias), controle da luz e teste do alarme.

## Ligações: e-paper → ESP32-C3

| Display (WeAct 1.54") | ESP32-C3 |
|---|---|
| VCC  | 3V3 |
| GND  | GND |
| SDA  | GPIO3 |
| SCL  | GPIO4 |
| CS   | GPIO7 |
| D/C  | GPIO1 |
| RES  | GPIO0 |
| BUSY | GPIO10 |

Pinos reservados: GPIO5/6 (OLED da placa), GPIO8 (LED da placa), GPIO18/19 (USB).
GPIO2 e GPIO9 são pinos de boot: só servem para botões.

## Luz, alarme e botões (opcional, ligar depois)

| Função | Pino | Observação |
|---|---|---|
| Lâmpada (MOSFET) | GPIO20 | PWM: 80% no 1º toque, 100% no 2º |
| Alto-falante / buzzer | GPIO21 | via transistor; pode dar um chiado curto ao ligar a placa |
| Botão LUZ | GPIO9 | é o botão **BOOT** da própria placa |
| Botão OFF | GPIO2 | botão entre o pino e o GND (sem resistor) |

Qualquer um dos dois botões desliga o alarme quando ele está tocando. Sem nada ligado nesses
pinos, o resto funciona normalmente, e o alarme e a luz podem ser testados pela página.

## Primeira vez

1. Grave o firmware (abaixo).
2. Sem Wi-Fi cadastrado, a placa cria a rede **Relogio-C3** (senha **relogio123**) e o e-paper
   mostra as instruções.
3. Conecte o celular nessa rede e abra **http://192.168.4.1**.
4. Em **Wi-Fi**, digite o nome e a senha da sua rede (2,4 GHz) e toque em **Salvar e reiniciar**.
5. Depois de reiniciar, a telinha OLED mostra o endereço da página na sua rede
   (também funciona **http://relogio.local** na maioria dos computadores e iPhones).

## Gravar o firmware

**Pelo navegador (sem compilar):** em web.esphome.io → **Connect** → **Install** → arquivo
`relogio-c3-FULL.bin`, gravado no endereço 0x0.

**Pela Arduino IDE:**
1. Bibliotecas: **GxEPD2**, **Adafruit GFX**, **ArduinoJson** (7.x) e **U8g2**.
2. Placa: **ESP32C3 Dev Module**, USB CDC On Boot **Enabled**,
   Partition Scheme **Huge APP (3MB No OTA/1MB SPIFFS)** (o padrão de 1,2 MB fica quase cheio).
3. Ajuste `TZ_INFO`, `LATITUDE` e `LONGITUDE` no início do sketch.

**Pelo PlatformIO:** abra esta pasta (`relogio-c3/`) e rode `pio run -t upload`.

Se a placa não aparecer para gravar: segure **BOOT**, aperte e solte **RST**, solte **BOOT**.
