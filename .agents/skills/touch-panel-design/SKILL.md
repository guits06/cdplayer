---
name: touch-panel-design
description: >-
  Sistema de diseño "Contraportada" del panel táctil (touch-panel/cdpanel.cpp,
  SDL2, 800x480). Úsala siempre que se cree o cambie cualquier cosa visible en
  el panel: pantallas, botones, listas, modales, avisos, iconos, colores,
  fuentes, gestos o animaciones, aunque el encargo sea pequeño o no mencione
  "diseño". No se aplica a la web ni a la app Android.
---

# Panel táctil: estilo Contraportada

El panel imita la contraportada de un CD: la música a la izquierda, a sangre,
y una ficha impresa a la derecha. Todo lo nuevo debe parecer parte de la misma
pieza. Antes de dibujar, busca la pantalla existente más parecida y cópiale la
estructura.

## Principios
- Solo lo necesario. Cada dato aparece una vez. Lo técnico (IP, hashes, rutas,
  buffer) va en una vista de detalles, nunca en la principal.
- Plano: rectángulos, líneas de 1 px y bloques de color. Sin esquinas
  redondeadas, sombras, tarjetas dentro de tarjetas ni adornos.
- Jerarquía por tamaño y peso, no por más colores.
- Una acción principal por pantalla, en bloque de acento.

## Rejilla (800x480)
| Zona | Medida |
|---|---|
| Panel izquierdo (portada, progreso, letra, nombre grande) | x 0-480 |
| Columna derecha | x 480-800 |
| Margen interior | 32 (izquierda), 16 (derecha) |
| Cabecera derecha | y 0-88, `header()`, línea de acento de 3 px en y=85 |
| Filas | 48 de alto desde y=88, 5 visibles, separador `UI_LINE` |
| Transporte | 80 de alto (normalmente y=328), `transport()` |
| Botonera | y 416-480, 1, 2 o 3 botones a partes iguales |

Excepciones ya existentes: la vista de letra con controles pone la columna de
320 a la izquierda; los detalles del ripeo usan una rejilla de dos columnas a
todo el ancho.

## Color
- Fijos: `UI_PAPER` (fondo), `UI_INK` (texto), `UI_LINE` (separadores y
  desactivado), `UI_WHITE` (texto sobre oscuro o acento).
- Por canción: `g_theme_cur.accent`, `bg_mid`, `bg_deep`, `lyrics_active`,
  `lyrics_dim`. Sale de la portada; no lo sustituyas por un color fijo.
- Texto secundario: `lerp_color(UI_INK, UI_PAPER, 0.35f)`.
- No añadas constantes de color nuevas. Si el acento es claro, comprueba que el
  texto blanco se lee encima.

## Tipografía
Archivo (`fonts/`, DejaVu de reserva y fuente CJK para japonés). Usa `UiFonts`:

| Campo | pt y peso | Uso |
|---|---|---|
| huge | 60 ExtraBold | una cifra protagonista |
| big | 44 ExtraBold | nombre grande del panel izquierdo |
| title | 26 ExtraBold | título de canción, álbum o modal |
| head | 19 ExtraBold | cabecera y botones grandes |
| body | 16 Medium | filas y botones pequeños |
| small | 13 Medium | etiquetas secundarias |

Dibuja texto siempre con `text()` y pasa `max_w` cuando el contenido venga de
fuera, para que recorte con puntos suspensivos.

## Textos
En español, cortos y con mayúscula solo inicial (nada de TODO MAYÚSCULAS).
Verbos en los botones: "Expulsar", "Restaurar 100 %". Estados en curso con "…".
Para volver al reproductor usa "Volver al CD".

## Componentes
Reutiliza `fill`, `text`, `header`, `row`, `button`, `transport`, `cell` y los
`draw_icon_*`. No dibujes un botón a mano. Si falta una pieza, créala como
función junto a estas.

- Lista: fila activa con fondo oscuro y relleno de acento según el progreso;
  texto blanco.
- Desactivado: texto `UI_LINE` y sin zona táctil (`A_NONE` o sin `g_hits`).
- Destructivo: confirma con segundo toque ("¿Confirmar?", 3 s) o con modal.
- Modal: velo `{0x0E,0x10,0x15,200}`, ficha `UI_PAPER` centrada, franja de
  acento de 6 px, botones de 64 abajo; la acción principal a la derecha.
  Limpia `g_hits` antes para bloquear lo de detrás.

## Toques y gestos
- Zona táctil mínima de 48 px de alto; transporte, 80.
- Toda zona se registra en `g_hits` con un `Act` al dibujarla.
- Al pulsar, destello de 160 ms (`g_pressed_act`, `g_pressed_until`).
- Horizontal: reproductor, DAC y volumen.
- Arriba en el reproductor: ripeo. Arriba en ripeo: detalles. Abajo: volver.
- Vertical sobre la letra: tamaño de letra. Doble toque sobre la letra:
  traducción. No reutilices estos gestos.
- Todo gesto necesita además un botón o un texto que lo anuncie.

## Movimiento
- Cambio de pantalla: 280 ms, ease-out, en el eje del gesto.
- Cambio de vista: 350 ms (la letra entra de lado; BT, PC y carga, desde abajo).
- Sin animaciones decorativas nuevas. Sube los fps solo mientras algo se mueve.

## Rendimiento (Raspberry Pi 3B)
Sin red ni disco en el hilo de dibujo y sin crear texturas en cada fotograma.

## Antes de terminar
1. `make` sin errores ni avisos nuevos.
2. Captura de cada pantalla tocada con las opciones `--preview-*` (añade una
   si la vista es nueva) y compárala con las existentes.
3. Prueba título larguísimo, japonés, sin portada y portada muy clara.
4. Di qué no has probado en la pantalla táctil real.
