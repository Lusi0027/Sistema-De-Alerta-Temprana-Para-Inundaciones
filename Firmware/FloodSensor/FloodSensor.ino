/*
  Sistema de alerta temprana para inundaciones — firmware del prototipo (ESP32)
  Versión ajustada al prototipo a escala (recipiente transparente + jeringa).

  - Mide la distancia al agua con un HC-SR04 (mediana de 5 muestras).
  - Calcula nivel y velocidad de subida, y decide verde / amarillo / rojo
    LOCALMENTE: el semáforo funciona aunque no haya WiFi ni internet.
  - Envía cada lectura a Supabase desde una tarea aparte, para que el envío
    (que tarda varios segundos) nunca congele los LED ni el buzzer.
  - El servidor valida el token y recalcula el estado con los umbrales
    guardados en la base de datos.

  Antes de compilar: copia secrets.example.h a secrets.h y llénalo.
  Placa: "ESP32 Dev Module" (Arduino IDE con el paquete esp32 instalado).

  ¡IMPORTANTE! El pin ECHO del HC-SR04 entrega 5 V y el ESP32 tolera 3.3 V.
  Usa un divisor de voltaje (1 kΩ del ECHO al pin y 2 kΩ del pin a GND) o un
  módulo compatible con 3.3 V (HC-SR04P).
*/

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include "secrets.h"

// ------------------------- Pines -------------------------
const int PIN_TRIG         = 5;
const int PIN_ECHO         = 18;   // con divisor de voltaje
const int PIN_LED_VERDE    = 25;   // cada LED con resistencia de 220 Ω
const int PIN_LED_AMARILLO = 26;
const int PIN_LED_ROJO     = 27;
const int PIN_BUZZER       = 14;   // zumbador activo

// ------------------ Calibración y umbrales ------------------
// Deben coincidir con los de la página de Ajustes (el servidor usa los suyos).

// Distancia del sensor al fondo del recipiente VACÍO.
// Calibrada con el propio sensor: marca 20.8 cm (regla: 20.7 cm).
// Con el recipiente vacío, el Monitor Serie debe mostrar nivel=0.0.
// Si mueves el sensor, recalibra: con el recipiente vacío, anota el valor
// estable de "dist" y ponlo aquí.
const float ALTURA_SENSOR_CM    = 20.8;

const float NIVEL_AMARILLO_CM   = 6.0;
const float NIVEL_ROJO_CM       = 10.0;
const float VEL_AMARILLO_CM_MIN = 1.0;
const float VEL_ROJO_CM_MIN     = 2.0;
const bool  BUZZER_ACTIVO       = true;   // pon false si no conectas el buzzer

// Modo de prueba: además de cada lectura, muestra en el Monitor Serie el
// PROMEDIO de las últimas 10 lecturas (con 2 decimales). Sirve para comparar
// contra la regla sin escoger una lectura a ojo. No afecta las alertas ni el
// envío a Supabase. Ponlo en false cuando termines las pruebas.
const bool  MODO_PRUEBA         = true;
const int   N_PROMEDIO          = 10;     // 10 lecturas = 10 s con medición cada 1 s

// Límites de lectura válida del sensor.
const float DIST_MIN_CM         = 2.0;    // zona ciega del HC-SR04
const float MARGEN_FONDO_CM     = 3.0;    // tolerancia por debajo del fondo
const float DIST_MAX_CM         = ALTURA_SENSOR_CM + MARGEN_FONDO_CM;  // más allá = lectura falsa

// Histéresis: evita que el semáforo parpadee cerca de un umbral.
const float HISTERESIS_CM       = 1.0;    // para bajar, el nivel debe estar 1 cm bajo el umbral
const int   LECTURAS_PARA_BAJAR = 15;     // y mantenerse así 15 mediciones seguidas (~15 s)

// ------------------------- Tiempos -------------------------
const unsigned long INTERVALO_MEDICION_MS      = 1000UL;   // mide cada 1 s
const unsigned long INTERVALO_HISTORIAL_MS     = 3000UL;   // guarda una muestra de historial cada 3 s
const unsigned long INTERVALO_ENVIO_NORMAL_MS  = 10000UL;  // en verde, envía cada 10 s
const unsigned long INTERVALO_ENVIO_ALERTA_MS  = 10000UL;  // en amarillo/rojo, cada 10 s (no bajar de 5 s)
const unsigned long REINTENTO_WIFI_MS          = 30000UL;
const unsigned long VENTANA_VEL_MIN_MS         = 60000UL;  // compara contra muestra de hace >= 60 s
const unsigned long VENTANA_VEL_MAX_MS         = 300000UL; // y de hace <= 5 min

// ------------------------- Estado -------------------------
enum Estado { VERDE, AMARILLO, ROJO, ERROR_SENSOR };
Estado estadoActual = VERDE;

struct Muestra { unsigned long t; float nivel; };
const int N_HIST = 100;              // 100 muestras x 3 s = 5 min de historia
Muestra hist[N_HIST];
int histN = 0;
int histPos = 0;
unsigned long ultimaMuestraHist = 0;

int fallosSeguidos = 0;
int bajadasSeguidas = 0;
float ultimoNivel = 0;               // último nivel válido (cm)
unsigned long ultimaMedicion = 0;
unsigned long ultimoEnvio = 0;
bool primeraVez = true;

// Comunicación con la tarea de envío (corre en el otro núcleo).
volatile bool  envioPendiente = false;
volatile float distanciaPorEnviar = 0;

// ===================== Medición =====================
float lecturaUnica() {
  digitalWrite(PIN_TRIG, LOW);
  delayMicroseconds(2);
  digitalWrite(PIN_TRIG, HIGH);
  delayMicroseconds(10);
  digitalWrite(PIN_TRIG, LOW);
  unsigned long duracion = pulseIn(PIN_ECHO, HIGH, 30000UL);  // tope ~5 m
  if (duracion == 0) return NAN;
  return duracion * 0.0343f / 2.0f;  // velocidad del sonido a ~20 °C
}

// Mediana de 5 muestras: descarta lecturas sueltas erróneas (gotas, insectos, rebotes).
// Solo acepta distancias dentro del rango físico del recipiente.
float medirDistanciaCm() {
  float v[5];
  int n = 0;
  for (int i = 0; i < 5; i++) {
    float d = lecturaUnica();
    if (!isnan(d) && d >= DIST_MIN_CM && d <= DIST_MAX_CM) v[n++] = d;
    delay(30);
  }
  if (n < 3) return NAN;
  for (int i = 1; i < n; i++) {            // ordenar (inserción)
    float x = v[i];
    int j = i - 1;
    while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; j--; }
    v[j + 1] = x;
  }
  return v[n / 2];
}

// Velocidad de subida (cm/min) contra la muestra más reciente de hace >= 60 s.
float calcularVelocidad(float nivelActual) {
  unsigned long ahora = millis();
  for (int k = 1; k <= histN; k++) {
    int idx = (histPos - k + N_HIST) % N_HIST;
    unsigned long edad = ahora - hist[idx].t;
    if (edad >= VENTANA_VEL_MIN_MS && edad <= VENTANA_VEL_MAX_MS) {
      return (nivelActual - hist[idx].nivel) / (edad / 60000.0f);
    }
  }
  return 0.0f;
}

void guardarMuestra(float nivel) {
  hist[histPos] = { millis(), nivel };
  histPos = (histPos + 1) % N_HIST;
  if (histN < N_HIST) histN++;
}

// ---- Modo de prueba: promedio de las últimas N_PROMEDIO distancias válidas ----
float ventanaDist[N_PROMEDIO];
int ventanaN = 0;
int ventanaPos = 0;

void registrarParaPromedio(float distancia) {
  ventanaDist[ventanaPos] = distancia;
  ventanaPos = (ventanaPos + 1) % N_PROMEDIO;
  if (ventanaN < N_PROMEDIO) ventanaN++;
}

float promedioDistancia() {
  float suma = 0;
  for (int i = 0; i < ventanaN; i++) suma += ventanaDist[i];
  return suma / ventanaN;
}

// Clasificación pura, sin histéresis.
Estado clasificar(float nivel, float vel) {
  if (nivel >= NIVEL_ROJO_CM || vel >= VEL_ROJO_CM_MIN) return ROJO;
  if (nivel >= NIVEL_AMARILLO_CM || vel >= VEL_AMARILLO_CM_MIN) return AMARILLO;
  return VERDE;
}

// Sube al instante; baja solo con margen de histéresis y varias lecturas seguidas.
Estado decidirEstado(float nivel, float vel) {
  Estado crudo = clasificar(nivel, vel);

  // Viniendo de un error de sensor no hay estado previo que proteger.
  if (estadoActual == ERROR_SENSOR) { bajadasSeguidas = 0; return crudo; }

  // Igual o más grave que el estado actual: se aplica de inmediato.
  if (crudo >= estadoActual) { bajadasSeguidas = 0; return crudo; }

  // Quiere bajar. ¿Sigue pegado al umbral? Entonces se mantiene el estado.
  if (clasificar(nivel + HISTERESIS_CM, vel) >= estadoActual) {
    bajadasSeguidas = 0;
    return estadoActual;
  }

  // Está claramente por debajo: exige varias lecturas seguidas para bajar.
  if (++bajadasSeguidas >= LECTURAS_PARA_BAJAR) {
    bajadasSeguidas = 0;
    return crudo;
  }
  return estadoActual;
}

// ===================== Salidas =====================
void actualizarSalidas() {
  unsigned long ahora = millis();
  if (estadoActual == ERROR_SENSOR) {
    bool on = (ahora / 400) % 2 == 0;      // los tres LED parpadean: falla del sensor
    digitalWrite(PIN_LED_VERDE, on);
    digitalWrite(PIN_LED_AMARILLO, on);
    digitalWrite(PIN_LED_ROJO, on);
    digitalWrite(PIN_BUZZER, LOW);
    return;
  }
  digitalWrite(PIN_LED_VERDE,    estadoActual == VERDE);
  digitalWrite(PIN_LED_AMARILLO, estadoActual == AMARILLO);
  digitalWrite(PIN_LED_ROJO,     estadoActual == ROJO);
  bool pita = BUZZER_ACTIVO && estadoActual == ROJO && (ahora / 500) % 2 == 0;
  digitalWrite(PIN_BUZZER, pita);
}

void pruebaDeLuces() {
  const int leds[3] = { PIN_LED_VERDE, PIN_LED_AMARILLO, PIN_LED_ROJO };
  for (int i = 0; i < 3; i++) {
    digitalWrite(leds[i], HIGH);
    delay(300);
    digitalWrite(leds[i], LOW);
  }
}

// ===================== Red =====================
void gestionarWiFi() {
  static unsigned long ultimoIntento = 0;
  if (WiFi.status() == WL_CONNECTED) return;
  if (millis() - ultimoIntento < REINTENTO_WIFI_MS) return;
  ultimoIntento = millis();
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

bool enviarLectura(float distanciaCm) {
  if (WiFi.status() != WL_CONNECTED) return false;

  // OJO: setInsecure() no valida el certificado del servidor. Sirve para el
  // prototipo; en una instalación real usa client.setCACert(...) con la CA raíz.
  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(5000);
  String url = String(SUPABASE_URL) + "/rest/v1/rpc/registrar_lectura";
  if (!http.begin(client, url)) return false;

  http.addHeader("Content-Type", "application/json");
  http.addHeader("apikey", SUPABASE_ANON_KEY);
  if (String(SUPABASE_ANON_KEY).startsWith("eyJ")) {   // clave anon clásica (JWT)
    http.addHeader("Authorization", String("Bearer ") + SUPABASE_ANON_KEY);
  }

  String cuerpo = String("{\"p_token\":\"") + DEVICE_TOKEN +
                  "\",\"p_distancia_cm\":" + String(distanciaCm, 1) + "}";
  int codigo = http.POST(cuerpo);
  Serial.printf("Envio -> HTTP %d\n", codigo);
  http.end();
  return codigo >= 200 && codigo < 300;
}

// Tarea de envío: corre aparte, así el POST nunca bloquea LED ni buzzer.
void tareaEnvio(void *param) {
  for (;;) {
    if (envioPendiente) {
      float d = distanciaPorEnviar;
      enviarLectura(d);
      envioPendiente = false;
    }
    vTaskDelay(100 / portTICK_PERIOD_MS);
  }
}

// ===================== Arduino =====================
void setup() {
  Serial.begin(115200);
  pinMode(PIN_TRIG, OUTPUT);
  pinMode(PIN_ECHO, INPUT);
  pinMode(PIN_LED_VERDE, OUTPUT);
  pinMode(PIN_LED_AMARILLO, OUTPUT);
  pinMode(PIN_LED_ROJO, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_BUZZER, LOW);
  pruebaDeLuces();

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  unsigned long inicio = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - inicio < 15000UL) delay(250);
  Serial.println(WiFi.status() == WL_CONNECTED ? "WiFi conectado" : "Sin WiFi: modo local");

  // Tarea de envío en el núcleo 0 (el loop() corre en el núcleo 1).
  xTaskCreatePinnedToCore(tareaEnvio, "envio", 12288, NULL, 1, NULL, 0);
}

void loop() {
  unsigned long ahora = millis();
  gestionarWiFi();

  if (primeraVez || ahora - ultimaMedicion >= INTERVALO_MEDICION_MS) {
    ultimaMedicion = ahora;
    float distancia = medirDistanciaCm();

    if (isnan(distancia)) {
      Serial.println("Medicion invalida (fuera de rango o sin eco)");
      if (++fallosSeguidos >= 3) {
        // Si el nivel ya era alto, lo más probable es que el agua esté pegada
        // al sensor (zona ciega del HC-SR04): mantener ROJO, no mostrar error.
        estadoActual = (ultimoNivel >= NIVEL_AMARILLO_CM) ? ROJO : ERROR_SENSOR;
        bajadasSeguidas = 0;
      }
    } else {
      fallosSeguidos = 0;
      float nivel = ALTURA_SENSOR_CM - distancia;
      if (nivel < 0) nivel = 0;
      float vel = calcularVelocidad(nivel);

      // El historial se guarda solo cada 3 s, aunque se mida cada 1 s.
      if (histN == 0 || ahora - ultimaMuestraHist >= INTERVALO_HISTORIAL_MS) {
        guardarMuestra(nivel);
        ultimaMuestraHist = ahora;
      }

      ultimoNivel = nivel;
      estadoActual = decidirEstado(nivel, vel);
      Serial.printf("dist=%.1f cm  nivel=%.1f cm  vel=%.2f cm/min  estado=%d\n",
                    distancia, nivel, vel, (int)estadoActual);

      // Modo de prueba: promedio móvil, solo cuando ya hay N_PROMEDIO lecturas.
      if (MODO_PRUEBA) {
        registrarParaPromedio(distancia);
        if (ventanaN == N_PROMEDIO) {
          float promDist = promedioDistancia();
          float promNivel = ALTURA_SENSOR_CM - promDist;
          if (promNivel < 0) promNivel = 0;
          Serial.printf("   >> PROMEDIO %d: dist=%.2f cm  nivel=%.2f cm\n",
                        N_PROMEDIO, promDist, promNivel);
        }
      }

      // Pide el envío a la tarea aparte (si la anterior ya terminó).
      unsigned long intervalo = (estadoActual == VERDE) ? INTERVALO_ENVIO_NORMAL_MS
                                                         : INTERVALO_ENVIO_ALERTA_MS;
      if (!envioPendiente && (primeraVez || ahora - ultimoEnvio >= intervalo)) {
        distanciaPorEnviar = distancia;
        envioPendiente = true;
        ultimoEnvio = ahora;
      }
    }
    primeraVez = false;
  }

  actualizarSalidas();
}