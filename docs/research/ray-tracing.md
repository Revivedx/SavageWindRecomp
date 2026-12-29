# Ray tracing y path tracing en Savage Wind: viabilidad y plan (2026-11-24; fases 0 y 1 y primeros cortes de las fases 2 y 3 el 2026-11-26)

Documento de diseño. De RT existen la fase 1 casi entera y un primer corte de la fase 2, en una rama local (ver sus secciones). El plan sale de leer el renderer actual
(`runtime/nvn/`, `docs/SAVAGE-WIND.md`, `docs/motion-vectors-spike.md`). La geometría de la escena está **medida**
(sección "Fase 0: medidas"); los tiempos de GPU y los bytes por triángulo de un BLAS siguen siendo **estimaciones**
hasta que la fase 1 construya estructuras de verdad.

## Veredicto

| Qué | ¿Viable? | Tamaño | Nota |
|---|---|---|---|
| Trazado en espacio de pantalla (GI, reflejos, sombras de contacto) sobre el G-buffer | Sí, riesgo bajo | Pequeño | Sin hardware RT, sirve en cualquier GPU. No es "RT" de verdad, pero da buena parte del cambio visual. |
| RT híbrido por hardware: sombras del sol, oclusión ambiental, reflejos, GI de un rebote | Sí, riesgo medio-alto | Grande (el mayor trabajo gráfico del proyecto hasta ahora) | El problema no es trazar rayos: es darle a la GPU la escena en espacio de mundo y saber el material de lo que el rayo toca. |
| Path tracing en tiempo real que sustituya la luz del juego | Parcial | Muy grande, después del híbrido | Posible como modo híbrido experimental en GPU altas (visibilidad primaria del G-buffer, rebotes trazados). No será un path tracer "de referencia": falta geometría fuera de cámara y los materiales de los impactos son aproximados. |
| Path tracing acumulado con la cámara quieta (modo foto) | Sí, una vez hecho el híbrido | Mediano sobre el híbrido | Es la forma honesta de ofrecer "path tracing": sin denoiser, converge en 1-2 s. |

Recomendación: hacerlo por fases, cada una entregable por sí sola y detrás de una opción apagada por defecto
(Video > Ray tracing). La fase 1 (geometría en espacio de mundo + estructura de aceleración + vista de depuración) es
la que decide si lo demás sale: si ahí la escena trazada no coincide con la rasterizada, se para sin haber tocado nada
que vean los jugadores.

## Fase 0: medidas (2026-11-26)

Instrumentación desechable en la rama local `rt-phase0` (`runtime/nvn/vulkan/rt_spike.c` y un gancho en `exec.c`
`draw_`, `SAVAGEWIND_RT_SPIKE=1`): cada 240 frames registra dos frames seguidos de los draws de escena (profundidad
`RS_SCENE` con test de profundidad) y de mapas de sombra (`RS_SHADOW`), y los compara. Corridas ocultas con guion
(Continue, quieto, andar, girar la cámara), runtime de `main` d2b4c0c6, juego 1.9.0, 1600x900 interno, 60 fps,
RTX 3080 Ti, en Meseta, Kakariko y Bosque Kolog. Solo cuenta geometría: no mide tiempos.

**Tamaño de la escena** (frame quieto, tras cargar):

| | Meseta | Kakariko | Bosque Kolog |
|---|---|---|---|
| G-buffer: draws / triángulos por frame | 2.167 / 0,54 M | 1.498 / 0,49 M | 2.118 / 0,77 M |
| G-buffer: mallas distintas / sus triángulos | 952 / 0,23 M | 727 / 0,25 M | 580 / 0,24 M |
| Pase forward (efectos, con blending) | 85 / 0,007 M | 121 / 0,010 M | 44 / 0,016 M |
| Sombras: draws / triángulos por frame | 947 / 0,38 M | 2.020 / 0,94 M | 903 / 0,55 M |
| Sombras: mallas distintas / sus triángulos | 220 / 0,11 M | 520 / 0,27 M | 181 / 0,15 M |
| Sombras: draws / triángulos que la escena no dibuja | 100 / 0,017 M | 559 / 0,22 M | 27 / 0,030 M |
| Con alfa-test (discard) en el G-buffer, triángulos | 31 % | 19 % | 48 % |
| Con huesos (cbuf >= 2 KB): draws / triángulos | 16 / 0,010 M | 24 / 0,015 M | 30 / 0,014 M |
| Mallas vistas tras ~1 min andando / triángulos | 6.027 / 1,24 M | (sin moverse) 1.890 / 0,63 M | 5.577 / 1,87 M |

Todos los draws son listas de triángulos. Casi nada va instanciado en el G-buffer (1-4 draws).

**Lo que dicen:**

1. **La escena es pequeña.** Medio millón de triángulos por frame, un cuarto de millón en mallas distintas. La
   estimación previa ("varios millones") era pesimista: los BLAS de lo visible son del orden de 20-30 MB, y todo lo
   visto en un minuto andando sin tirar nada, 100-200 MB (a 60-100 bytes por triángulo, cifra aún no medida).
2. **Los personajes no son problema.** 16-30 draws y 10-15 mil triángulos con huesos: refit de todos cada frame.
3. **La huella de constantes no sirve para decidir qué es estático.** Parado, solo el 39-67 % de los triángulos del
   G-buffer repite exactamente las constantes del frame anterior (sin contar el bloque de cámara); el resto cambia
   algo cada frame (viento en árboles y hierba: 0,07-0,14 M de triángulos leen además una textura que la GPU dibuja;
   0,06-0,27 M cambian constantes sin más, el máximo en el Bosque Kolog). Confirma la propuesta: decidir por el
   resultado (posiciones de mundo de muestra), no por las entradas. El peor caso, tratarlo todo como deformable,
   es un refit de ~0,3 M triángulos por frame.
4. **Los pases de sombra sí traen lo que la cámara no ve.** En Kakariko dibujan más triángulos que la escena, y 559
   draws (0,22 M triángulos) son rangos de índices que ningún pase de escena dibuja ese frame. En campo abierto
   aportan poco (0,02-0,03 M). Sus vertex shaders leen menos streams que los de escena, así que una malla de sombra
   y la misma de escena se emparejan por buffer de índices y rango, no por streams.
5. **El alfa-test pesa.** Entre un quinto y la mitad de los triángulos del G-buffer descartan píxeles (follaje). O van
   con any-hit (caro), o se quedan con las cascadas. Decisión para la fase 2, con medida de coste.

**G-buffer y puntos de inyección** (formatos del registro; shaders leídos con `SAVAGEWIND_SAVE_MSL=1`):

- Targets a 1600x900: 0 RGBA8 (bits de material; el terreno lo lee y escribe), 1 y 2 RGBA8 sRGB (albedo en el 1),
  3 y 4 RGBA8, 5 R11G11B10F (el buffer de luz), profundidad 0x34; un segundo subpase añade un target 7 R32F.
- Normales: RGBA8 leída como `n * 2 - 1`, sin codificación especial. La profundidad se lineariza con dos constantes
  del bloque de cámara (`cb3[16].x`, `cb3[14].x`) y la posición se reconstruye con rayos de vista interpolados.
- **Sombra del sol diferida:** tres fragment shaders de pantalla completa (`8c42c9bc921ed716`, `6e5c0c0e4e68df7d`,
  `2a77d31aaea378c2`) leen las cascadas (896x896x3 D16, `sampler2DArrayShadow`, 5-6 lecturas PCF cada uno) más los
  targets 3 y 4 (y 1 y 2), y escriben el target 5. Sustituir esas lecturas por una máscara trazada es un cambio
  acotado en el traductor para tres shaders.
- **Sombra en forward:** agua, terreno y hierba leen la copia R16 448x448x3 (`aaed7dc1f198ccc2`, `ff81794d26ec2784`,
  `3e0b11fb8ce124b6`, a 800x450) y `0f2db3c5362debb1` (200x112 y 100x56: luz volumétrica). Se quedan con las cascadas
  al principio.
- **Composición de luz:** nueve shaders de pantalla completa (`f607b5ab4c2f0720` y otros ocho) leen los targets 0-4;
  el que se leyó muestrea además un `samplerCube` (la probe) y un `sampler2DArray`: ahí entra el ambiente trazado.

**Queda sin medir** (pasa a la fase 1): tiempo real de build y refit, bytes por triángulo, dónde está la rugosidad,
dirección y color del sol y lista de luces locales en las constantes, y la escena en un santuario.

## Fase 1, primera parte: captura y estructura por frame (2026-11-26)

Rama local `rt-phase0`, detrás de `SAVAGEWIND_RT=1` (sin ella nada cambia: ni extensiones ni programas nuevos).
Hecho a lo bruto a propósito, para contestar antes de escribir la caché si la captura es correcta y cuánto cuesta
reconstruirlo todo:

- **Extensiones** (`device.c`): `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`,
  `VK_KHR_deferred_host_operations` y `bufferDeviceAddress`, solo si el dispositivo las tiene.
- **Captura** (`maxwell/translate.c`, `ShaderKey.rt_cap`): no hizo falta una variante compute. El propio vertex shader
  del draw, en una variante, escribe además la posición de cada vértice en un buffer, por índice de vértice; el draw
  se pinta igual. Así el pipeline sigue leyendo los atributos y el buffer de índices del juego sirve tal cual.
- **Posición sin z de clip.** La primera versión invertía la proyección completa y solo acertaba lo cercano: lejos,
  `z / w` es 1 menos casi nada y no quedan dígitos. La que funciona usa `w` de clip (la profundidad de vista, exacta)
  y deja `z` fuera. Posiciones relativas a la cámara de la escena, en ejes de mundo.
- **Estructura** (`vulkan/raytrace.c`): cada frame, un BLAS con todas las listas de triángulos del pase G-buffer
  (una geometría por draw, las de alfa-test marcadas no opacas) y un TLAS de una instancia.
- **Comprobación:** un pase compute traza dos rayos por píxel desde la cámara (todo, y solo lo opaco) y compara el
  punto de impacto con el que da la profundidad del juego. `SAVAGEWIND_RT_SHOT=<n>` guarda la imagen cada n frames.

**Medidas** (corridas ocultas con guion, runtime de `main` d2b4c0c6 más la rama, 1.9.0, 1280x720 interno, 60 fps,
RTX 3080 Ti; tiempos de GPU por timestamps alrededor de cada paso):

| | Meseta | Kakariko | Bosque Kolog | Vah Ruta (interior) |
|---|---|---|---|---|
| Mallas / triángulos capturados | 1.964 / 0,50 M | 1.284 / 0,45 M | 1.165 / 0,48 M | 626 / 0,24 M |
| BLAS, construcción completa (fast build) | 3,4-3,9 ms | 3,1 ms | 3,2-3,9 ms | 1,7 ms |
| TLAS | 0,03 ms | 0,03 ms | 0,03 ms | 0,03 ms |
| Dos rayos primarios por píxel | 3,6 ms | 2,6 ms | 2,5 ms | 2,0 ms |
| Tamaño del BLAS (sin compactar) | 26 MB | 23 MB | 25 MB | 12,5 MB |
| Píxeles a menos del 0,5 % de la profundidad | 73-84 % | 84,5 % | 83-94 % | 10-82 % |
| ... entre 0,5 % y 2 % | 0,6-2 % | 5,1 % | 2,5-6,5 % | 0,1 % |
| ... que casan al ignorar o atravesar alfa-test | 14-26 % | 10,3 % | 2-11 % | 0,5 % |
| **Sin explicar** (sin impacto, más cerca o más lejos) | 0,00-0,05 % | 0,01-0,02 % | 0,00-0,02 % | **17-90 %** |

54 bytes por triángulo, medido (la estimación era 60-100). Parado y andando dan lo mismo en mundo abierto.

**Lo que dicen:**

1. **La captura es correcta en mundo abierto**: menos del 0,05 % de los píxeles sin explicar en los tres sitios, en
   parado y en movimiento. El criterio de paso de la fase 1 se cumple ahí.
2. **Reconstruirlo todo cada frame cuesta 3-4 ms** de GPU en una 3080 Ti. Es jugable para probar, pero es un 20 % de
   un frame a 60 fps: la caché de BLAS estáticos y el refit siguen mereciendo la pena, y son lo siguiente.
3. **El alfa-test es el 10-26 % de los píxeles** en exteriores: sin any-hit con la textura, un rayo ve las tarjetas
   de follaje enteras. Confirma que es la decisión de coste de la fase 2.
4. **Vah Ruta falla.** (Diagnóstico inicial, erróneo: "falta el agua". La causa real y el arreglo están en la
   segunda parte: dos mundos con cámaras distintas en el mismo pase.)

**Hallazgos de implementación:**

- En los píxeles de cielo ningún rayo toca nada: el cielo no entra en la estructura.
- Los targets de la escena guardan la imagen al revés de lo que dice el `flip_y` de sus programas; medido, no
  explicado.
- El disparo de la construcción es el primer draw de pantalla completa a un target de escena de media resolución
  (`2be2b4c654bc45c0`, la reducción de profundidad), justo antes de los shaders de sombra del sol: el TLAS llega a
  tiempo para la fase 2.
- Cambiar `translate.c` y `shader.h` cambia el identificador del traductor: la caché de shaders se rehace una vez.
  El tamaño de `ShaderKey` no cambia (el campo nuevo va en relleno).

**Falta de la fase 1:** caché de BLAS (estático por posiciones de muestra, rígido por transformación, deformable con
refit), hilo propio, liberación diferida y presupuesto de VRAM (ahora son reservas fijas: 64 MB de vértices y 3 x 48 MB
de índices), claves nuevas en `precompile.c`, captura de los pases de sombra (`SAVAGEWIND_RT_SHADOW=1`, escrita y sin
probar), el agua de Vah Ruta, un santuario de verdad, medir el coste en fps con y sin, y la vista en pantalla (hoy es
un PNG). Con TAA activo la variante de captura convive con la de vectores (comparten push constants) pero no se ha
probado.

## Fase 1, segunda parte: estructuras por malla con refit (2026-11-26)

Misma rama, mismo equipo y resolución que la primera parte. `SAVAGEWIND_RT_MODE` elige: 1 (por defecto) lo de esta
sección, 2 lo mismo reconstruyendo cada malla cada frame, 0 la primera versión (un solo BLAS).

**Correcciones a la primera parte:**

- **Vah Ruta no fallaba por el agua.** Ningún draw quedaba fuera. En el interior de una Bestia Divina el juego dibuja
  en el mismo pase dos mundos con cámaras distintas (la mazmorra y el exterior, a 3,7 km en sus coordenadas) que
  representan el mismo ojo. Se unifican por espacio de vista: toda cámara en perspectiva del pase G-buffer se coloca
  con la rotación y la posición de la primera. Con eso Vah Ruta casa como el resto.
- **Culling de caras.** Un follaje grande visto desde atrás daba un frame con el 62 % de los rayos chocando antes de
  tiempo: el rasterizador descarta esas caras y un rayo no. Cada instancia lleva ahora el culling de su draw, para
  los rayos que lo pidan (los de la comprobación; los de sombra decidirán en la fase 2).

**Diseño.** Un BLAS por malla, que se conserva entre frames y se **reajusta** (refit) a las posiciones del frame, y
un TLAS con una instancia por malla. "Malla" es el rango de índices y los streams de un draw, más qué número hace
entre los draws iguales del frame. No se casa cada draw con "el mismo objeto" del frame anterior ni se decide qué es
estático: un refit solo exige los mismos triángulos, y la misma malla en otro sitio ajusta igual de bien. Evita los
dos problemas que el plan daba por necesarios (identidad entre frames y detección de estático por posiciones de
muestra) a cambio de reajustar todo cada frame. Los índices se copian una vez por malla, no por frame; una malla que
nadie pide en 240 frames se libera y su hueco se reutiliza.

**Medidas** (Kakariko quieto, 0,45 M de triángulos, 1.300 mallas):

| Modo | Estructuras por frame | Dos rayos primarios por píxel |
|---|---|---|
| 0: un BLAS reconstruido | 3,21 + 0,03 ms | 2,6 ms |
| 2: BLAS por malla, reconstruidos | 2,63 + 0,23 ms | 4,6 ms |
| 1: BLAS por malla, refit | **0,41 + 0,23 ms** | 5,0 ms |

Modo 1 en los cuatro sitios (guion con movimiento, ~140 muestras por sitio, una cada 30 frames):

| | Meseta | Kakariko | Bosque Kolog | Vah Ruta |
|---|---|---|---|---|
| Refit de todo + TLAS | 0,12 + 0,22 ms | 0,41 + 0,23 ms | 0,43 + 0,22 ms | 0,22 + 0,19 ms |
| Dos rayos primarios por píxel | 2,6 ms | 4,7 ms | 3,5 ms | 3,5 ms |
| Píxeles sin explicar, media | 0,08 % | 0,01 % | 0,00 % | 0,02 % |
| ... peor muestra | 6,8 % | 0,04 % | 0,01 % | 1,7 % |
| Mallas guardadas / MB de estructuras (máximo visto) | 2.762 / 40 | 1.343 / 32 | 8.324 / 173 | 9.147 / 205 |

**Lo que dicen:**

1. **El refit baja las estructuras de 3,2 ms a 0,6 ms por frame**, sin caché de estáticos y sin lógica de identidad.
2. **Trazar sale casi el doble de caro** (5,0 contra 2,6 ms en Kakariko): un TLAS de más de mil instancias que se
   solapan, y BLAS con permiso de refit. Con dos rayos por píxel los dos modos empatan en total; cuál gana depende de
   cuántos rayos lance la fase 2. Sin optimizar: juntar mallas pequeñas vecinas en un BLAS es lo primero a probar.
3. **La memoria sube al moverse**: al girar la cámara cambia qué número hace cada draw y se crean mallas nuevas
   (hasta 9.000 guardadas, 205 MB). Se liberan a los 4 s; hace falta un presupuesto de VRAM de verdad.
4. **Quedan frames sueltos sin casar** (2 de 139 muestras en Meseta y en Vah Ruta, hasta el 6,8 %). Sin investigar;
   coinciden con cargas y cortes del guion, no comprobado.

**Falta de la fase 1:** presupuesto de VRAM (`vram.c`) y arena de tamaño fijo (384 MB reservados), los frames sueltos,
hilo propio (medir antes el coste de CPU en el hilo de traducción: no medido), claves en `precompile.c`, captura de
pases de sombra (sin probar), un santuario de verdad, fps con y sin, TAA activo, y la vista en pantalla.

## Fase 1, cierre, y fase 2, primer corte: sombras del sol trazadas (2026-11-26)

**Lo que faltaba de la fase 1 y se cerró:**

- **Frames sueltos sin casar: tres causas, las tres de captura.** (1) Draws del pase G-buffer cuyo vertex shader no lee
  el bloque de cámara: se colocan con la cámara de la escena (escriben en el mismo espacio de clip). (2) Draws
  instanciados (hojas, partículas con profundidad): cada instancia escribe sus vértices a continuación de la anterior
  y la malla lleva todas. (3) Quads de 6 índices (suelo y agua planos) que una heurística heredada tomaba por draws de
  pantalla completa. Tras los tres arreglos, con ~135 muestras por sitio en movimiento: sin explicar 0,000-0,008 % de
  media, peor muestra 0,12 % (más un frame de carga al 1 % en Kakariko).
- **CPU:** 0,4-0,6 ms por frame en el hilo de traducción (mediana; Kakariko y Vah Ruta), 0,7 ms con los pases de sombra.
  No se ha movido a un hilo propio.
- **TAA activo:** funciona sin cambios (la variante de captura y la de vectores comparten push constants).
- **Pases de sombra:** se capturan (~0,95 M de triángulos más en Kakariko, los tres niveles de cascada) y quedan bien
  colocados: la comprobación sigue casando con ellos dentro. Los mapas de sombra se dibujan después del G-buffer, así
  que la estructura se construye ahora antes del primer draw de pantalla completa que lee un mapa de sombra
  (`8c42c9bc921ed716`), que es donde la fase 2 la necesita.
- **fps con y sin:** no medible con este equipo: sin límite, Kakariko da 360 fps (tope) con RT apagado, con captura y
  estructuras, y con la comprobación incluida.

**Sigue pendiente de la fase 1:** presupuesto de VRAM (arena fija de 384 MB; hasta 209 MB usados), claves en
`precompile.c`, hilo propio, un santuario de verdad, vista en pantalla, deduplicar lo que traen los pases de sombra
(cada proyector entra hasta cuatro veces: escena y tres cascadas; trazar la comprobación sube de 5 a 10-14 ms) y los
~185 draws del pase de escena que llegan después de construir la estructura.

**Fase 2, primer corte** (`SAVAGEWIND_RT_SHADOWS`):

- **Dirección del sol:** de la cámara del mapa de sombras, ya capturada (su eje +z en ejes de mundo). No hizo falta
  descifrar constantes de luz.
- **Máscara:** un pase compute lanza un rayo por píxel hacia el sol desde el punto que da la profundidad, a la
  resolución del pase de sombra del juego (640x360 con 1280x720 interno). 0,1-0,8 ms de GPU.
- **Inyección** (`maxwell_rt_shadow`, `translate.c`): los tres shaders de sombra del sol del juego, reconocidos por
  hash, pasan sus lecturas comparadas de las cascadas por una función que devuelve la máscara. El resto de lo que
  calculan (desvanecidos, sombra de nubes) no se toca. Variante de traducción propia, como el arreglo de hierba mojada.
- **Modos:** 1, todo proyecta y sustituye a las cascadas; 2, solo proyecta lo que no lleva alfa-test y se queda lo más
  oscuro entre rayo y cascada; 3, como 2 sin cascadas (para mirar).

**Resultado visto** (Meseta, capturas en `player-tests\rt-phase0\sh\`): las sombras trazadas salen en la imagen del
juego, nítidas y bien orientadas; con el sol invertido todo queda en sombra, que confirma el sentido. Modo 1: la
sombra de un árbol es la silueta de sus tarjetas de follaje enteras (no hay alfa-test en el rayo). Modo 2: se parece al
juego con sombras de contacto más nítidas en roca y grietas. Modo 3: roca y terreno con sombra propia limpia, sin
sombra de follaje.

**Falta de la fase 2:** alfa-test en el rayo (leer la textura del draw en el impacto: es lo que decide si el modo 1
vale), penumbra (cono según el tamaño del sol y denoise temporal: ahora el borde es duro y a media resolución), los
lectores en forward (agua, terreno, hierba y la luz volumétrica siguen con las cascadas), qué pasa de noche y en
interiores (sin cámara de sombra no hay sol: se queda la sombra del juego), medir contra las cascadas apagadas, y
probar en más sitios que la Meseta y Kakariko.

## Fase 2, segundo corte: híbrido con el follaje y penumbra (2026-11-26)

- **Modo 4 (`SAVAGEWIND_RT_SHADOWS=4`), el que resuelve el follaje sin alfa-test en el rayo.** Lo opaco proyecta por
  rayos. Un rayo que encuentra una malla con alfa-test termina ahí y deja la decisión a las cascadas del juego, que
  tienen todos los proyectores y el recorte de la textura. Donde no hay follaje en el camino, las cascadas no se usan:
  ni su acné ni su corte entre niveles. La máscara lleva en `.b` qué parte de los rayos pasó por follaje.
- **Penumbra:** `SAVAGEWIND_RT_SHADOW_RAYS` rayos por píxel (4 por defecto) repartidos en un cono del tamaño del sol
  (`SAVAGEWIND_RT_SUN_SIZE`, 0,008 rad), girados por píxel, y el shader del juego lee la máscara con un filtro 3x3.
  Sin acumulación temporal todavía.

**Coste del pase de sombra** (640x360, 4 rayos, RTX 3080 Ti): Meseta 1,9 ms, Kakariko 2,2 ms, Hateno 1,8 ms, Bosque
Kolog 1,2 ms, Vah Ruta 0,7 ms. Antes de cortar el rayo en la primera tarjeta de follaje, la Meseta costaba 3,4 ms; con
un rayo, 0,8 ms.

**Visto** (capturas `*-m0.png` original y `*-m4.png` en `player-tests\rt-phase0\sh\`): en la Meseta la sombra del
árbol recupera la forma del follaje; Kakariko y Hateno salen coherentes con el original, sin artefactos a la vista.
Juzgado sobre capturas quietas a 1280x720: falta verlo en movimiento y jugando.

**Falta:** alfa-test real en el rayo (quitaría la dependencia de las cascadas para el follaje), acumulación temporal
(con 4 rayos la penumbra tiene 5 niveles), lectores en forward, noche e interiores, y el coste de fps real en una GPU
que no vaya sobrada.

## Fase 2, corrección: quién proyecta (2026-11-26)

El usuario vio la hierba alta peor que con RT apagado. Causa: proyectaban todas las mallas de la escena, también la
hierba, que el juego deja fuera de sus mapas de sombra; cada brizna sombreaba a la de al lado y el prado salía oscuro
y con ruido. Dos cambios:

- **Solo proyecta lo que el juego dibuja en sus mapas de sombra** (máscara de instancia 2; las mallas de la escena, 1,
  quedan para la comprobación). Es la elección de proyectores del propio juego. `SAVAGEWIND_RT_CASTERS=3` vuelve a
  incluir la escena. De paso el pase baja de 1,9 a 1,0-1,4 ms en la Meseta.
- **Distancia mínima del proyector** (`SAVAGEWIND_RT_TMIN=<cm>:<por mil de la distancia>`, por defecto 50:10). Los
  mapas de sombra usan a veces otra malla que la de pantalla (otro nivel de detalle), y una superficie que queda justo
  debajo de la versión de sombra se sombreaba a sí misma: las paredes de roca salían oscuras. Con 50 cm más el 1 % de
  la distancia la Meseta queda como el original. Coste: se pierden las sombras de contacto más cortas que eso, que
  eran parte de la gracia. Solo se probó ese valor.

Con las dos correcciones, la captura de la Meseta es casi indistinguible del original (`pl-m0b.png` contra
`pl-m4-t50.png`): la hierba limpia, la sombra de Link y la del árbol en su sitio. Lo que el trazado aporta ahí es
poco visible; habrá que buscar las escenas donde las cascadas fallan (acné, corte entre niveles, sombras lejanas)
para saber si compensa.

## Fase 2, sombras suaves y prueba a 1440p (2026-11-26)

Pedido del usuario: probar a 2560x1440 con el preset Savage al 100 % de resolución y la cámara en movimiento, y que
las sombras trazadas sean más suaves, que se fundan.

- **Penumbra de verdad:** el cono pasa a 0,02 rad (cuatro veces el sol real) con 6 rayos por píxel, así el borde se
  abre con la distancia al proyector. La máscara cruda guarda la profundidad y un segundo pase la filtra 5x5 solo
  entre texels de profundidad parecida (sin que la sombra de algo cercano manche lo de detrás).
- **Margen de distancia mínima, corregido otra vez:** el 50:10 de antes borraba la sombra de Link sobre la hierba a
  sus pies. Queda en 15 cm más el 0,4 % de la distancia.
- **Cómo comparar:** dos corridas distintas no sirven a 1440p (cargan a ritmos distintos y la luz del amanecer cae en
  frames distintos; las primeras comparaciones de esta sesión mezclaron estados y no valen). `SAVAGEWIND_RT_AB=<n>`
  alterna trazado y sombras del juego cada n frames dentro de una corrida y lo anota en el log.

**Visto** (`player-tests
t-phase0\cam\pl-ab-0_0\` y `pl-ab-15_4\`, frames 5010 sin trazado y 5070 con él, misma
escena): la sombra del árbol sobre la roca y la de Link sobre la hierba salen más suaves y fundidas con el trazado; la
roca y la hierba, iguales. Con la cámara girando hay capturas alternas (5370 a 5550) pero no se han comparado una a
una, y una foto no dice si la penumbra parpadea.

**Coste a 1440p Savage 100 %** (RTX 3080 Ti, máscara 1280x720, 6 rayos): sombras 3,2-3,6 ms de GPU; estructuras
1,3 + 0,27 ms; 1,5 ms de CPU en el hilo de traducción. Con límite de 60 fps se mantuvo en 59,9-60 al final de las
corridas, con tramos a 56-58 durante cargas. No es barato: a 120 fps serían unos 5 ms de 8.

## Fase 3, primer corte: reflejos trazados (2026-11-26)

Pedido del usuario: que el agua refleje el mundo, y también las superficies y armas metálicas.
`SAVAGEWIND_RT_REFLECT=1`.

**Cómo dibuja el juego el agua.** No es un pase forward transparente: la superficie va al G-buffer (por eso ya estaba
en la profundidad y en la estructura) y la ilumina uno de los nueve shaders de composición por clase de material.
Saltándose cada uno y midiendo qué zona cambia: el del agua es `a8fbe9863c41ff3b`. Tres de los nueve
(`f607b5ab4c2f0720`, `83398146712c7a25`, `a8fbe9863c41ff3b`) sacan el reflejo especular del cubemap de entorno, a un
nivel de detalle que sigue la rugosidad; los otros seis usan otra sonda (array 2D).

**Diseño:**

- Un pase compute lanza, a media resolución, un rayo por píxel en la dirección de la vista reflejada en la normal
  del G-buffer (target 3, RGBA8 `n * 2 - 1`, en ejes de mundo: comprobado con una vista de depuración).
- **Color del impacto: la escena iluminada del frame anterior** (opción A del problema 3). El punto de impacto se
  proyecta con la cámara del frame anterior y toma el color que tenía en pantalla. Lo que no estaba en pantalla, o
  un rayo que no toca nada, deja el cubemap del juego. Se desvanece hacia los bordes de la pantalla.
- Los tres shaders de composición pasan sus lecturas del cubemap por una función que mezcla el color trazado según
  el nivel de detalle que pedían: lecturas nítidas (agua, metal pulido) lo toman entero; las borrosas, el cubemap.
  Así es el propio juego quien decide cuánto refleja cada superficie.

**Visto** (`player-tests\rt-phase0\water\stable-off.png` contra `stable-refl.png`, 720p; y a 1440p Savage en
`cam\st-refl\`): el río del Establo de la Ribera pasa de un gris plano a reflejar la orilla, la arboleda y el puente.

**Coste a 1440p Savage 100 %** (RTX 3080 Ti): con el reflejo a resolución completa, sombras + reflejos eran 8,6 ms de
GPU y la corrida bajaba a 45-52 fps de media con límite de 60. A media resolución, 5,0 ms en total y 59,9 fps de media
(mínimo 40 en cargas).

**Límites y sin verificar:**

- **Metal y armas: no comprobado.** El mecanismo los cubre si su clase de material es una de las tres que leen el
  cubemap; no se ha buscado una escena con un arma metálica para verlo, ni se sabe qué clase usan.
- El color sale de la imagen final del frame anterior (10 bits, ya con tono aplicado y con el HUD dibujado): puede
  reflejar elementos del HUD y su brillo no está en la misma escala que el cubemap. A la vista en el río no se nota.
- No se comprueba que el punto de impacto fuese visible en el frame anterior: un reflejo puede coger el color de algo
  que lo tapaba.
- Un frame de retraso, sin reproyección de lo que se mueve; el follaje refleja como tarjetas enteras.
- Solo mirado en un sitio, en fotos quietas. La primera versión copiaba una textura equivocada (el agua salía morada).

## Fase 3, Dominio Zora y qué refleja y qué no (2026-11-26)

Pedido del usuario: probar en el Dominio Zora, cuyo suelo es piedra reluciente.

- **Primera prueba: ningún cambio.** Con lluvia el juego no dibuja los tres shaders de composición con cubemap sino
  sus tres versiones "mojado" (`970f06ddc0d6fa0a`, `b19a04739cefe2b2`, `dae9df4164496f40`, las del arreglo de hierba
  mojada), que no estaban en la lista. Añadidas: el suelo mojado refleja ahora las lámparas y las rocas
  (`player-tests/rt-phase0/water/zora-off.png` contra `zora-r1.png`).
- **Los otros seis shaders de composición no tienen reflejo de entorno.** Lo que parecía una sonda (un
  `sampler2DArray`) se lee con las coordenadas de pantalla: es un buffer de luz. Los materiales de esas clases no
  reflejan nada en el juego original, y por tanto tampoco con esto: el mecanismo actual solo mejora un reflejo que el
  juego ya hacía. Entre ellos está la clase de los personajes (`ec9c39a52f0aac1e`).
- **Consecuencia para metal y armas:** reflejarán solo si su material cae en una de las clases con cubemap. Para las
  demás habría que **añadir** el reflejo, y eso exige saber qué canal del G-buffer guarda el brillo o la rugosidad de
  cada píxel (targets 0, 2 y 4 sin descifrar). Sin hacer.
- `SAVAGEWIND_RT_REFLECT=2` (diagnóstico): el color trazado entero, sea cual sea el nivel de detalle que pedía la
  lectura del cubemap.

## Fase 3, brillo del material y reflejo añadido (2026-11-26)

**G-buffer descifrado en lo que hace falta.** Los shaders de composición leen del G-buffer solo las normales (target
3), el albedo (target 1) y la profundidad. El alfa del albedo, por 255, lleva en sus **3 bits altos el nivel de brillo
del material** (0 a 7): el shader lo convierte en su exponente especular, 2 elevado a (nivel - 2). Los 5 bits bajos,
sin descifrar. Vista de depuración: `SAVAGEWIND_RT_REFL_DEBUG=4`. En el Dominio Zora: suelo y roca nivel 0, Link
nivel medio, la forja ornamental zora nivel alto. El target 0 son bits de material (Link aparte); el 4, otro vector
tipo normal.

**Reflejo añadido** (`SAVAGEWIND_RT_REFL_ADD=<fuerza>`, 0,5 por defecto, 0 lo quita): cinco de las seis clases sin
reflejo de entorno (`ec9c39a52f0aac1e`, `885045460b17b7fb`, `966dae9aeabc743a`, `513a7bc28dd8faf8`,
`93be9efe796c375b`) suman al final el color trazado, pesado por el brillo del píxel (nada por debajo del nivel 3,5,
todo desde 6,5). La sexta (`e107910420e44c9f`) no lee el brillo y se deja.

**Visto y no visto:** en el Dominio Zora el efecto del reflejo añadido es mínimo: lo único con brillo alto en pantalla
son los filetes de la forja, de pocos píxeles. El suelo refleja por la vía del cubemap (clases mojadas), no por esta.
**No se ha comprobado un arma metálica**: la partida de prueba lleva una rama. Los umbrales y la fuerza están puestos
a ojo, y el color añadido viene de la imagen final (no está en la escala de la luz del juego ni teñido por el metal).

## Fase 3, personajes y equipo metálico (2026-11-26)

Prueba con la partida del 100 % (copia en `player-tests/rt-phase0/save100`; la original no se toca): Link con
equipo metálico, arco y espada a la espalda.

- **El "brillo" del alfa del albedo no sirve en personajes:** Link y todo lo que lleva tienen un único nivel (2). En
  la clase de los personajes esos bits no distinguen metal de tela.
- **El alfa de las normales (target 3) es la máscara especular en personajes:** arco, espada y herrajes salen
  blancos, tela y piel oscuros. También el pelo sale blanco (su brillo propio).
- **Reflejo en personajes:** la clase `ec9c39a52f0aac1e` suma el color trazado pesado por esa máscara (nada por
  debajo de 0,55, todo desde 0,9) en lugar del nivel de brillo.

**Visto** (`metal/m100-off-on.png`, recorte ampliado, de noche, fuerza 1,0): el arco y el arma cogen algo del color
del entorno, un matiz verdoso y azulado que sin reflejo no está. Es sutil: Link ocupa poco, es de noche, la espada
va envainada y el equipo se ve por detrás. **No hay todavía una foto donde se vea una hoja metálica reflejando algo
reconocible.** El pelo entra en la máscara y recibe reflejo sin deber; no se ha excluido.

## Fase 3, agua de cerca y reflejo de Link (2026-11-26)

Pedido del usuario: desenvainar la espada, y ponerse al borde de un lago a ver si se refleja Link. Partida del
100 %, Establo de la Ribera, mediodía (`SAVAGEWIND_TEST_TIME=12`), Link andando hasta meterse en el río. Comparación
con dos corridas completas (RT apagado contra reflejos), capturas en `player-tests/rt-phase0/lake/full-off.png` y
`full-on.png`, y `sword/water-off.png` y `water-on.png`.

- **De cerca el agua del juego ya refleja el entorno** (cielo, hierba, la tienda), en suave. La primera comparación
  en el río lejano, donde el agua original se veía gris plana, daba una idea exagerada de la mejora.
- **Con reflejos trazados sí aparece el reflejo de Link** bajo él, y los de los postes y las balas de heno, nítidos.
  Sin ellos, de Link solo se ve su sombra.
- **Pero el agua queda peor en conjunto en estas tomas:** pierde el azul del cielo y sale más oscura y a manchas.
  Causas probables, sin comprobar: el rayo sustituye la lectura del cubemap por el color de la orilla que tiene
  delante (correcto en geometría, pero sin la mezcla suave que hace el juego), el color viene de la imagen final ya
  con niebla y tono, y la normal del agua mete ruido de un píxel a otro sin filtrar.
- **La espada:** el botón de ataque la desenvaina, pero en las tomas queda oculta (hierba alta en una, bajo el agua
  en la otra). Sigue sin haber una foto de una hoja metálica reflejando.

**Conclusión provisional:** los reflejos trazados aportan lo que al juego le falta (objetos y personajes concretos en
el agua) pero, tal como están, estropean lo que el juego ya hacía bien. Antes de darlos por buenos hace falta filtrar
el resultado (espacial y temporal) y mezclarlo con el reflejo del juego en lugar de sustituirlo.

## Fase 3, arreglo del agua (2026-11-26)

Tres cambios tras ver que el reflejo trazado estropeaba el agua de cerca:

- **Mezcla, no sustitución:** el color trazado entra como mucho al 70 % sobre la lectura del cubemap; el reflejo suave
  del cielo y la tierra que ya hacía el juego queda debajo.
- **Solo lo cercano:** el impacto cuenta entero hasta 40 m y se desvanece hasta 160 m. Una ladera lejana ya no
  sustituye al cielo del cubemap; lo próximo (Link, postes, objetos, la orilla) sí se refleja.
- **Filtro al leer:** cuatro lecturas bilineales del color premultiplicado por su confianza.

**Visto** (`player-tests/rt-phase0/shore/`, partida del 100 %, mediodía): con Link metido en el agua (`front-on.png`)
el agua vuelve a verse limpia y azul y conserva su reflejo. Con Link en la orilla, casi fuera del agua, y la cámara
del lado del agua (`w383-on.png` contra `w383-off.png`, y el recorte `w383-off-on-crop.png`): con RT se ve el reflejo
invertido de Link y de la orilla de hierba; sin RT, solo su sombra.

**Pegas:** las dos corridas no dejan a Link en el mismo punto exacto (en una queda más metido), así que la comparación
vale para "hay reflejo o no", no píxel a píxel. En el recorte ampliado se nota el patrón de la media resolución en el
reflejo de la hierba. Sin acumulación temporal: no se sabe si tiembla con el oleaje.

## Fase 3, acumulación temporal del reflejo (2026-11-26)

- Cada frame se traza un píxel distinto de cada bloque 2x2 (en cuatro frames, todos), y el resultado se mezcla al
  20 % con el del frame anterior, leído donde ese punto de la superficie estaba en pantalla entonces (misma matriz
  que el color del impacto). Fuera de pantalla no hay historia y se usa el frame tal cual.
  `SAVAGEWIND_RT_REFL_ACCUM=0` lo quita.
- **Visto** (`player-tests/rt-phase0/shore/acc-before-after-crop.png`): el patrón de la media resolución desaparece y
  el reflejo queda continuo. `acc-move.png`: Link fuera del agua en la orilla tras girar la cámara 200 frames, sin
  artefactos a la vista en la foto.
- **Coste a 1440p Savage 100 %** con sombras y reflejos: 5,0 ms de GPU (igual que antes de acumular), 0,9 ms de CPU,
  59,9 fps de media con límite de 60 (mínimo 44 en cargas).
- **Sin comprobar:** estelas. Con un 20 % por frame, algo que se mueve deja su reflejo anterior unos cinco frames, y
  no hay rechazo de historia. Solo se ve jugando.

## De dónde partimos

Lo que el renderer ya sabe de BOTW, y que hace esto abordable:

- **El juego es diferido.** El pase de geometría escribe un G-buffer de 6 targets (albedo en el 1; sus shaders escriben
  0, 1 y 3, algunos el 5), una D16 con el ID de material y la profundidad; la composición de luz lee normales, albedo,
  profundidad lineal, la probe (cubemaps 64x64 R11G11B10) y los buffers de luz. Después va un pase forward de efectos y
  transparentes. Para RT híbrido esto es lo mejor que podía pasar: los rayos primarios no hacen falta, salen del
  G-buffer.
- **Identidad de cada draw e historia de sus constantes** (`vulkan/mvec.c`): cada draw de escena tiene clave (shaders,
  streams de vértices, rango de índices) y huella de sus constantes; casa con el frame anterior en el 93-99 %.
- **Variantes de shader desde el traductor** (`maxwell/translate.c`, `ShaderKey.mvec`): ya se emite una segunda copia
  del vertex shader de cada draw de escena con otras entradas. Una variante más, "captura", es el mismo mecanismo.
- **Hechos medidos en el spike de vectores:** ningún draw de escena tiene vértices reescritos por la CPU; todo lo que
  mueve un vértice está en constant buffers (también las paletas de huesos) o en texturas que lee el vertex shader
  (alturas de terreno, viento; ~la mitad de los draws); 2.300-3.900 draws de escena por frame.
- **Cámara** (`mvec_camera`, `mvec_camera_now`): matrices actual y anterior, near/far, FOV, jitter.
- **Cascadas del sol identificadas** (`RS_SHADOW`, `vk_is_shadow_copy`, `vk_shadow_direct`): el runtime ya sabe qué
  pases son sombras y quién las lee.
- **Denoisers y reconstrucción a mano:** TAA propio con vectores por objeto, DLSS (y su descarga en el PC del jugador),
  FSR 3, XeSS.

Lo que falta por completo: ninguna extensión de RT en `device.c` (`VK_KHR_acceleration_structure`,
`VK_KHR_ray_query`, `VK_KHR_deferred_host_operations`, buffer device address), transform feedback sin implementar, y
ningún conocimiento de la escena en espacio de mundo: el runtime solo ve draws cuyo vertex shader (código del juego)
saca posiciones en clip space.

## Los cuatro problemas de verdad

### 1. Geometría en espacio de mundo

Un BLAS necesita triángulos en un espacio fijo; el juego entrega vértices crudos más un programa que los transforma.

**Propuesta: captura por compute.** Para cada vertex shader de escena, el traductor emite una variante compute: el
mismo cuerpo, ejecutado por vértice (no por triángulo rasterizado), que escribe la posición a un buffer. La posición
de clip antes de dividir por w es función lineal de la de mundo, así que `inv(viewProj) * clip` la recupera sin la
pérdida de precisión de la profundidad ya dividida (la matriz es la de `mvec_camera`; se trabaja relativo a la cámara
para no perder bits lejos del origen). Junto a la posición se capturan los varyings que haga falta para el material
(UV; ver problema 3).

La escena medida es pequeña (0,5-0,8 M de triángulos por frame, 0,25 M en mallas distintas), pero reconstruirlo todo
cada frame sigue siendo trabajo tirado. Reparto:

- **Estático** (terreno, edificios, rocas, árboles sin viento): se captura una vez por identidad de draw, BLAS
  construido y compactado, se reutiliza. Como las constantes llevan matrices dependientes de la vista (el 99 % cambian
  al mover la cámara), "no ha cambiado" no se decide por la huella de constantes sino por el resultado: unas pocas
  posiciones de mundo de muestra por draw, comparadas con las guardadas.
- **Rígido en movimiento** (objetos empujados, armas, plataformas): mismo BLAS, cambia la transformación de su
  instancia en el TLAS (transformación ajustada a las muestras; si no es rígida, pasa a deformable).
- **Deformable** (personajes con huesos, tela, hierba al viento): recaptura y *refit* por frame, con presupuesto
  (los más cercanos primero; el resto cada N frames).
- **Hierba e instanciados masivos:** fuera del BLAS al principio (no proyectan sombra trazada, siguen recibiéndola);
  alfa-test en any-hit es lo más caro de RT y la hierba es el peor caso.
- TLAS reconstruido cada frame (barato: miles de instancias).

Todo el trabajo de CPU (decidir, casar, programar builds) va en un hilo propio, como los vectores desde el
2026-11-13: en el hilo de render no cabe (ya es el cuello de botella).

### 2. Lo que la cámara no ve

El juego descarta por frustum y por distancia en CPU: lo que queda detrás de Link o fuera de plano no se dibuja, así
que no existe para un rayo. Es el límite principal de calidad, sobre todo para reflejos y GI. Mitigaciones, por orden:

1. **Los pases de sombra también se capturan.** Las cascadas dibujan desde el sol, con su propio frustum: traen los
   proyectores de sombra fuera de cámara. Para sombras del sol trazadas esto cubre casi todo.
2. **Caché persistente:** un BLAS estático no se tira cuando su draw deja de llegar; vive mientras esté dentro de un
   radio de la cámara y quepa en el presupuesto de VRAM. Al girar la cámara, lo ya visto sigue ahí.
3. **Recurso de pantalla:** un rayo que no toca nada usa la probe del juego (cielo/ambiente) como hasta ahora.
4. **A investigar, no comprometido:** ensanchar el culling del juego con un parche (como `draw_distance.c` hace con el
   presupuesto de actores; cuesta CPU del juego), o usar el mundo de colisión que el juego ya tiene en memoria como
   geometría gruesa fuera de cámara.

### 3. Material en el punto de impacto

En el primer impacto (el píxel) el G-buffer lo da todo. En un impacto secundario (lo que se ve en un reflejo, lo que
rebota la luz) solo hay un triángulo. Opciones:

| Opción | Calidad | Coste |
|---|---|---|
| A. Si el impacto cae en pantalla, usar el color ya iluminado del frame anterior (reproyectado) | Buena donde aplica | Bajo |
| B. Proxy por draw: UV capturados + la textura de albedo del draw (la que su fragment shader escribe al target 1; se identifica por shader) | Media: sin capas, sin mezcla de terreno | Medio; un array de texturas bindless |
| C. Ejecutar el fragment shader del juego como hit shader | Exacta | Muy alto: ~1.850 shaders de G-buffer más como variantes, todos los varyings capturados, sin derivadas para mips. Descartado salvo para un conjunto pequeño (terreno, agua) |

Propuesta: A + B, con el terreno como caso especial si B no basta. Para sombras y oclusión ambiental este problema no
existe (solo importa si el rayo toca algo); por eso van primero.

### 4. Meter el resultado en la imagen del juego

La luz la compone el juego con sus shaders. Hay que sustituir términos concretos:

- **Sombra del sol:** el shader que lee las cascadas recibe en su lugar una máscara de sombra trazada (variante del
  traductor, igual que `vk_shadow_direct` ya le cambia la fuente). Las cascadas dejan de hacer falta para la vista
  (ahorro), pero su pase sigue sirviendo de fuente de geometría, a menor resolución.
- **Ambiente / probe:** la lectura de la probe en la composición pasa a un buffer de irradiancia trazada.
- **Reflejos:** se suman en el pase forward o tras la composición, pesados por la rugosidad del G-buffer.
- **Estilo:** BOTW sombrea personajes con rampa cel. El ID de material de la D16 permite dejar la rampa intacta y
  cambiar solo su entrada (sombra, ambiente). Un path tracer que ignore esto cambia el arte del juego: no se hace.

Falta por descifrar (fase 0): codificación exacta de normales, dónde está la rugosidad/especular, qué shader lee las
cascadas, dirección y color del sol y lista de luces locales en los buffers de luz.

## Fases

Cada fase termina con números (fps a 60/120/sin límite, ms de GPU, VRAM, antes/después intercalado) y una vista de
depuración. Todo detrás de `SAVAGEWIND_RT=1` hasta que una fase esté para jugadores.

**Fase 0 — Medir (spike, sin RT). Hecha el 2026-11-26: ver "Fase 0: medidas".** Instrumentación desechable como la del spike de vectores:
vértices y triángulos por frame y por clase (estático / rígido / deformable / instanciado), cuántos BLAS únicos, cuánta
geometría añaden los pases de sombra, VRAM estimada; descifrar el G-buffer y los buffers de luz (lista de arriba).
Salida: este documento con las estimaciones sustituidas por medidas, y decisión de seguir o no.

**Fase 0.5 — Espacio de pantalla (opcional, independiente).** GI y reflejos por ray marching sobre profundidad y
color, sombras de contacto. Sin extensiones, sirve en todas las GPU (también Deck). Obliga a resolver el problema 4
(dónde inyectar) con poco riesgo, y queda como nivel "bajo" de la opción final.

**Fase 1 — Infraestructura RT.** Extensiones y detección (`gpu_select.h`, `device.c`; sin RT la opción no aparece),
variante de captura en el traductor, caché de BLAS, TLAS por frame, hilo propio, liberación diferida
(`vk_defer_*`), presupuesto de VRAM (`vram.c`). **Criterio de paso:** vista de depuración que traza rayos primarios y
compara su profundidad con la del G-buffer; error bajo en Meseta, Kakariko, Bosque Kolog y un santuario, en parado y
en movimiento. Entran las claves nuevas en `precompile.c` para no compilar en juego.

**Fase 2 — Sombras del sol trazadas.** Un rayo por píxel hacia el sol (cono según su tamaño angular: penumbra real),
`ray query` en compute, denoise temporal con los vectores que ya hay. Primera fase visible para jugadores. Sustituye
el acné, el peter-panning y el corte entre cascadas.

**Fase 3 — Oclusión ambiental y reflejos.** RTAO a media resolución. Reflejos en agua y superficies lisas con
material A + B.

**Fase 4 — GI difusa de un rebote.** Sondas de irradiancia en rejilla alrededor de la cámara (tipo DDGI: estable,
barato, tolera bien geometría incompleta) antes que GI por píxel. Sustituye la probe ambiental del juego.

**Fase 5 — Path tracing.**
- *Modo foto:* cámara quieta, acumulación de N rebotes con sol, cielo, luces locales y emisivos; sin denoiser.
- *Tiempo real experimental:* visibilidad primaria del G-buffer, 1 muestra por píxel, ReSTIR para luz directa e
  indirecta, y un denoiser: DLSS Ray Reconstruction (NVIDIA; su DLL se descargaría en el PC del jugador como la de
  DLSS, nunca incluida) o NRD (todas las marcas; revisar su licencia contra la MIT del proyecto antes de vendorizar).
  El pase forward de efectos y transparentes sigue rasterizado encima.

## Hardware y coste (estimado, a confirmar en fase 0)

- **Requisito:** Vulkan con `ray_query`: RTX 20 o superior, RX 6000 o superior, Intel Arc. La Steam Deck lo expone
  por RADV pero no tiene potencia: solo fase 0.5. macOS/Metal (sin mantener): no. La ruta Vulkan 1.2 de hardware
  antiguo no se toca.
- **Tiempo de GPU** a 1440p en una gama RTX 3080 Ti: sombras ~1-2 ms; AO + reflejos ~2-4 ms; GI por sondas ~1-2 ms;
  path tracing en tiempo real 12-25 ms más el denoiser. Con el objetivo de 8 ms / 120 fps, las fases 2-4 caben
  combinadas con un upscaler; el path tracing en tiempo real es un modo de 30-60 fps.
- **VRAM:** con la escena medida, 20-30 MB para lo visible y 100-200 MB para una caché de todo lo visto en un minuto
  (a 60-100 bytes por triángulo compactado, sin medir). Cabe en tarjetas de 8 GB; en 4-6 GB, RT apagado.
- **CPU:** el objetivo es <0,3 ms añadidos al hilo de render; el resto en su hilo.
- **Shaders:** una variante de captura por vertex shader de escena (~1.100) más las de inyección; alarga la
  precompilación solo con RT activado.

## Riesgos

1. La captura no reproduce la escena (vertex shaders con trucos de clip space, depth bias, billboards): se ve en la
   fase 1 y se excluyen por shader.
2. Geometría fuera de cámara insuficiente: reflejos y GI con huecos al girar. Acotado por la caché y el recurso de
   pantalla; no resuelto del todo sin tocar el culling del juego.
3. Coste de refit de personajes en escenas llenas (Kakariko, establos).
4. Vegetación con alfa: o no proyecta sombra trazada, o cuesta mucho. Puede obligar a mezclar cascadas (vegetación)
   con rayos (lo demás).
5. Drivers: RT añade otra superficie de fallos por marca; los builds asíncronos y las estructuras en vuelo tienen que
   respetar el modelo de sincronización de `vk.h`.
6. Mantenimiento: cada shader parcheado por hash es una dependencia de la versión del juego (objetivo 1.9.0).

## Qué no se hará

- Incluir, alojar o enlazar geometría, texturas o datos del juego: todo se captura en ejecución del volcado del
  jugador.
- Copiar de proyectos de decompilación para entender formatos de escena.
- Activarlo por defecto o cambiar la imagen de quien no lo encienda.
- Poner las opciones en los menús del juego: van en Video del menú de Savage Wind.

## Fase 2/3, prueba del usuario jugando (2026-11-26)

Prueba visible a 1440p, preset Savage, RTX 3060. Tres observaciones y lo que resultó de cada una.

**Dos sombras por personaje (una suave, una nítida).** Reproducido en el Rancho del Río a las 17 h con la cámara
desde arriba. Causa: en el modo híbrido los rayos que cruzan una malla con textura recortada dejan la decisión a las
cascadas del juego. Link tiene piezas sólidas (sombra de los rayos, suave) y piezas recortadas (pelo, bordes de tela:
sombra de las cascadas, nítida), así que proyectaba las dos. Arreglo: una malla recortada de las pasadas de sombra
cuyo vertex shader lee una paleta de huesos (constant buffer 5 de un kilobyte o más) proyecta entera en los rayos. Las
hojas de los árboles, que no tienen huesos, siguen en las cascadas. `SAVAGEWIND_RT_NO_SKIN_CUT=1` vuelve a lo anterior.
Los shaders de fragmento de las pasadas de sombra se listan con `SAVAGEWIND_RT_SHADOW_FS=1`.

**Rayas / puntos en las sombras.** Las bandas de puntos de la captura del usuario (sombra del establo sobre el suelo
y el carro) no se han reproducido. Sí se vio un patrón regular en la penumbra, y se añadió acumulación temporal al
filtro de la máscara: el patrón de los rayos gira cada frame y el filtro mezcla un quinto del frame actual con lo que
ese punto de la superficie tenía en el anterior (reproyectado con la cámara anterior, rechazado si la profundidad no
coincide). La máscara filtrada pasa a RGBA16F y guarda la profundidad en `.a`. `SAVAGEWIND_RT_SHADOW_ACCUM=0` lo
quita. Queda un serrado de 2 píxeles en los bordes que no es ruido: el juego calcula su sombra a 1280x720 y la amplía
sin filtrar; con su sombra dura no se nota y con una penumbra suave sí. Arreglarlo pide encontrar la pasada que lee
ese buffer y darle la máscara filtrada a resolución completa.

**"No hay reflejos en el agua".** La captura es cenital: el rayo reflejado sube al cielo y no toca nada, así que ahí
se ve el cubo del juego, como sin ray tracing. En ángulo rasante sí hay reflejo (las rocas de la orilla y el propio
Link en la charca del rancho, comparado en una misma corrida con `SAVAGEWIND_RT_AB`). El peso del reflejo sigue la
reflectancia que el juego da al agua, baja al mirar hacia abajo.

Con el sol bajo los rayos sombrean más terreno que las cascadas (laderas enteras a lo lejos), porque alcanzan 4 km
y las cascadas no. No se ha comprobado contra una referencia cuál de las dos acierta.

## Serrado de la sombra y reflejos de espejo (2026-11-26, segunda ronda)

**Serrado de 2 píxeles.** El juego ilumina la escena a mitad de tamaño (buffer de luz de 1280x720 a 1440p) y sus
pasadas de composición toman, para cada píxel, la luz de uno de los cuatro texels de alrededor, el más cercano en
profundidad. Con su sombra dura eso no se ve; con la penumbra trazada salían dientes de dos píxeles. Las doce pasadas
de composición (`maxwell_rt_comp_pass`) pasan ahora sus lecturas de texturas del tamaño de la máscara por `rt_lb`:
donde los cuatro texels están a la misma profundidad (la `.a` de la máscara) se interpolan, y donde no, vale la
elección del juego. Solo con sombras trazadas; `SAVAGEWIND_RT_LIGHT_SMOOTH=0` lo quita. Las pasadas que leen el
objetivo de la sombra diferida se listan con `SAVAGEWIND_RT_MASK_READERS=1`. Visto en el Rancho del Río: la sombra de
Link y la de la valla salen sin dientes. Coste sin medir por separado.

**Reflejos.** Tres cambios:

- El color de lo que toca el rayo se toma de la pantalla; si ese punto está tapado por algo más cercano, el color era
  el de lo que tapa. Ahora se compara la profundidad del punto con la del buffer en ese sitio y, si queda detrás, el
  rayo no cuenta y vale el cubo del juego.
- El alcance pasa de apagarse entre 40 y 160 m a hacerlo entre 1500 y 3000 m. El límite corto se puso por las manchas
  oscuras de laderas lejanas, que venían del punto anterior.
- La parte del reflejo nítido que toma el color trazado sube de 0,70 a 0,95 (`SAVAGEWIND_RT_REFL_MAX`).

El agua refleja como espejo donde está quieta (la charca del rancho: banderas, valla y poste invertidos). En el lago
el agua tiene oleaje en sus normales y el reflejo sale roto y estirado, como corresponde. Lo que no se ve en pantalla
(detrás de la cámara, fuera del encuadre, la cara oculta de las cosas) no tiene color que dar y ahí sigue el cubo del
juego: es el límite de tomar el color de la imagen. Quitarlo pide sombrear el punto tocado con su material.

El juego ya da por sí mismo un reflejo ondulado de lo cercano en esa charca; el trazado lo sustituye por uno con la
geometría real, y sale más oscuro cuando lo reflejado está en sombra trazada.

Nota de pruebas: al cambiar una opción que retraduce shaders la carga tarda más y la entrada con guion (por número de
frame) cae antes de tiempo; la segunda corrida con la caché caliente es la que vale.

## Agua sin reflejo y estela de la sombra (2026-11-26, tercera ronda)

Posición del usuario: `swr:1 x=-854.37 y=205.85 z=1901.39 yaw=-75.1 pitch=-44.3 hour=15.20` (estanque junto al Templo
del Tiempo). Las pruebas pasan a hacerse con el punto de control (`SAVAGEWIND_CONTROL`, `tools/swctl.py`: `goto`,
`look`, `shot`), que coloca a Link y la cámara exactamente; el guion por número de frame no era repetible.

**El agua no reflejaba el mundo.** Dos causas, vistas con vistas de depuración nuevas (`SAVAGEWIND_RT_REFLECT=3`: solo
el color trazado, magenta donde no hay; `SAVAGEWIND_RT_REFL_DEBUG=6`: hasta dónde llega cada rayo; 7 y 8: la normal y
la dirección de vista usadas):

- El juego dibuja el agua en el G-buffer después de las primeras pasadas diferidas, que es donde se construye la
  estructura y se trazaba. En ese momento el píxel del lago es el fondo, no la superficie, y el rayo salía del fondo.
  Ahora los reflejos se trazan en el volcado y otra vez justo después de esos dibujos tardíos (`rtr_reflect_late`,
  antes del primer dibujo a pantalla completa que sigue); la copia a la historia se hace una vez, antes de la primera
  pasada de composición (`rtr_reflect_done`). No sirve trazar en la composición: para entonces el juego ha reutilizado
  la textura de normales (media pantalla con otra cosa). `SAVAGEWIND_RT_REFL_LATE=0` vuelve a trazar solo en el volcado.
- Las normales del agua son un mapa de ondas de pocos grados; un rayo por cada una dispersaba el reflejo en vetas.
  Las superficies casi horizontales (normal.y > 0,94) llevan su normal 56/64 hacia la vertical antes de reflejar
  (`SAVAGEWIND_RT_REFL_FLAT=<0..63>`).

Resultado en esa posición: el acantilado, el islote y las rocas se ven invertidos en el agua. Límites: lo que no está
en pantalla no se refleja (mirando hacia abajo desde la orilla, el mundo reflejado queda fuera del encuadre, y la cara
de Link, que mira a la cámara, tampoco se ve desde el agua); el cielo sigue viniendo del cubo del juego.

Se probó leer las normales como espacio de vista (`SAVAGEWIND_RT_NORMAL_VIEW=1`, ahora por defecto) con las dos
orientaciones del eje vertical; la buena es derecha x adelante. `=2` fuerza la normal vertical, `=0` las lee tal cual.

**Estela de la sombra al moverse.** La acumulación de la máscara mezclaba un quinto por frame sin más, y al andar
quedaba la sombra anterior unos frames, en bloques del tamaño de la máscara. La historia se recorta ahora al mínimo
y máximo de los rayos de este frame en el vecindario 5x5: donde la sombra se ha ido no queda nada de ella, y en la
penumbra sigue promediando. Sin comprobar en movimiento: la prueba con guion hizo trepar a Link por la roca.

## Reflejo de lo que no está en pantalla: caché de color por triángulo (2026-11-27)

Hasta aquí el color de un reflejo salía solo de la imagen del frame anterior: un rayo que tocaba algo fuera del
encuadre, tapado por otra cosa o de espaldas a la cámara no devolvía nada y quedaba el cubo del juego.

Se descartó sombrear el punto tocado con su material (UV y textura de cada malla): el terreno, que es casi todo lo
que refleja un lago, mezcla capas de un array de texturas con UV derivadas de la posición, y habría que rehacer su
shader. En su lugar hay una **caché de color**, independiente del material:

- Cada malla guardada tiene 4 celdas por triángulo (centro y tres esquinas, por baricéntricas) en un buffer de
  170 MB, en el sitio que ya ocupa en los índices guardados (`instanceCustomIndex` = primer índice / 3).
- Un pase de cómputo (`k_fill_src`) lanza un rayo primario por cada píxel de media resolución (el mismo píxel del
  2x2 que el reflejo de ese frame). Si toca lo que dice el buffer de profundidad, la celda de ese triángulo toma el
  color iluminado que el punto tenía en el frame anterior, mezclado al 30 % con lo que tenía.
- El reflejo, cuando lo tocado no está en pantalla o está tapado, usa la celda (o la media de las otras celdas del
  triángulo). Lo que sí está en pantalla sigue saliendo de la imagen, que es más nítida.
- Las celdas de una malla nueva se ponen a cero al crearla.
- Solo en superficies casi horizontales (el agua). En roca y hierba el reflejo propio es un desenfoque del cubo, y
  lo que añadiera la caché volvería a entrar en ella frame tras frame.

`SAVAGEWIND_RT_REFL_CACHE=0` la quita; `SAVAGEWIND_RT_REFL_DEBUG=9` muestra solo la caché.

Comprobado en `swr:1 x=-854.37 y=205.85 z=1901.39 yaw=-75.1 pitch=-44.3 hour=15.20` (1440p, RTX 3060, ejecución
oculta): tras mirar una vez hacia arriba, con pitch -44 el agua refleja el acantilado que queda fuera del encuadre,
que antes no salía (`player-tests/rt-phase0/lago/cc-on-44b.png`).

Límites:

- **Solo lo que se ha visto alguna vez.** Una cara nunca mostrada a la cámara no tiene color. La malla se suelta a
  los 240 frames sin dibujarse y su caché con ella.
- **Solo lo que el juego dibuja.** Lo que el juego descarta por estar fuera del encuadre no entra en la estructura
  y ningún rayo lo toca. Arreglarlo pide tocar el descarte del juego.
- El color guardado es el de cuando se vio: luz, sombra y niebla de ese momento.
- 4 celdas por triángulo: en triángulos grandes de terreno el reflejo de lo no visible sale borroso.
- El lecho del lago guarda el color del agua (el pase lee la profundidad antes de dibujarse el agua). No se ha
  visto que estorbe.
- Coste sin medir bien: en dos ejecuciones ocultas no intercaladas, sombras + reflejos pasaron de 12.1 a 15.5 ms
  de GPU con la caché. Falta medirlo intercalado.

### Link no se reflejaba: lo dibujado después de construir la estructura (2026-11-27)

El juego dibuja unos 210 draws del G-buffer (32 000 triángulos: los personajes, Link entre ellos, y el agua) después
de los primeros pases diferidos, que es donde se construye la estructura del frame. Esos draws se contaban como
"left out, drawn after the structure was built" y ningún rayo los tocaba: el agua reflejaba el paisaje pero no a Link.

Ahora, mientras el reflejo espera su segundo trazado, esos draws también se capturan. `rtr_reflect_late` construye o
reajusta sus mallas, las añade a las instancias del frame, rehace el nivel superior y solo entonces traza. La caché
de color se rellena en ese segundo pase cuando lo hubo en el frame anterior (así ve también a Link y al agua), y en
el primero si no. `rtr_pending()` ya no cuenta esas capturas tardías, para que no disparen otro flush.

En superficies horizontales el rayo sale 12 cm por encima (`SAVAGEWIND_RT_REFL_LIFT`: 1 nada, 2 30 cm): el agua está
ahora en la estructura. En la prueba no cambió nada entre 0, 12 y 30 cm.

Comprobado con una cámara fija baja sobre el lago mirando a Link metido hasta la cintura
(`SAVAGEWIND_TEST_CAM="ex,ey,ez,ax,ay,az"`, gancho de prueba en `hle/freecam.c`): cara, pelo y túnica salen
invertidos en el agua junto a las ruinas (`player-tests/rt-phase0/lago/l8_crop.png`). Con la cámara normal del juego,
mirando hacia abajo, el reflejo casi no se ve: a ese ángulo el agua del juego apenas refleja (Fresnel), y es correcto.

Sin medir: el coste del segundo nivel superior y de los reajustes tardíos. No hay comparación antes/después en el
mismo encuadre.

## Opciones de Vídeo decididas (2026-11-27)

Decisión del usuario, tomando como referencia el menú de Control:

- **Organización:** un interruptor general de Ray Tracing y, debajo, cada efecto con su propio Off/On.
- **Efectos:** sombras RT (hecho), reflejos RT en agua (hecho), reflejos RT en superficies opacas (por hacer), luz indirecta RT (por hacer).
- **Calidad:** resolución del trazado (mitad o completa), muestras por píxel (1, 2, 4, 8), distancia de trazado, y reflejo de lo que está fuera de pantalla (Off/On, la caché de color de 170 MB).
- **Sin soporte:** las filas se muestran en gris con el texto "Tu gráfica no soporta ray tracing".

Todo va en el menú de Savage Wind, apagado por defecto.

## Menú de ray tracing: primera versión (2026-11-27)

Las filas están en Opciones avanzadas de Vídeo (pantalla de opciones del juego y menú F1): Ray tracing, Sombras, Reflejos, Reflejos de fuera de pantalla, Muestras (1/2/4/8) y Distancia (Cerca/Media/Lejos). Ajustes nuevos en `settings.h`: `rt`, `rt_shadows`, `rt_reflections`, `rt_offscreen`, `rt_samples`, `rt_distance`. Ray tracing viene apagado; con él encendido, sombras, reflejos y fuera de pantalla vienen encendidos, 4 muestras y distancia Lejos.

**Qué pide reinicio.** El interruptor general y los dos efectos se aplican desde el próximo inicio. Los efectos van dentro de los shaders del juego (variantes de las pasadas de sombra y de composición), que se traducen al arrancar, igual que "Corrección de hierba mojada" y "Estrellas"; no hay mecanismo para retraducirlos en marcha. Muestras y distancia se aplican al momento. "Fuera de pantalla" se apaga al momento, pero encenderlo pide reinicio porque su memoria (170 MB) se reserva al arrancar.

**Sin soporte.** `device.c` mira siempre si la gráfica puede (antes solo con `SAVAGEWIND_RT`), y las filas salen en gris con "Tu gráfica no soporta ray tracing". Las extensiones solo se piden si el ajuste está encendido.

**Variables de entorno.** Con `SAVAGEWIND_RT` definida mandan las variables, como antes, y los ajustes no cuentan: las pruebas automáticas no cambian. La pasada de diagnóstico (`SAVAGEWIND_RT_CHECK`) queda apagada cuando se enciende desde el menú.

**Medido** (corrida oculta, 1440p, Meseta, hora fija y cielo despejado, `gpuprof`, alternando valores en la misma corrida):

| Ajuste | GPU del frame |
|---|---|
| 1 muestra | 22,1 / 22,3 ms |
| 4 muestras | 27,0 ms |
| 8 muestras | 33,0 / 33,1 ms |
| Distancia Cerca frente a Lejos | 27,0 frente a 27,0 ms |
| Fuera de pantalla apagado | 24,7 ms (2,4 ms menos) |

Las cifras absolutas son de una corrida oculta con el escritorio en uso; valen las diferencias.

**Pendiente.**
- La distancia, tal como está (longitud máxima del rayo: 1000, 2000 o 4000 m), no ahorra nada. Para que sirva tiene que ser distancia desde la cámara: más allá, la sombra y el reflejo del juego.
- Las muestras solo afectan a las sombras; los reflejos trazan un rayo cada 2x2 píxeles.
- Resolución del trazado (mitad o completa): sin hacer.
- Las filas no se han visto en pantalla y el efecto visual de muestras y distancia no se ha juzgado a ojo.
- Solo hay traducción al español; el resto de idiomas muestra el inglés.

## Estado al publicar como trabajo en curso (2026-11-27)

Todo lo anterior está en `main` local y en `test` como un solo commit, "Ray tracing (work in progress)". Viene apagado: quien no toque Vídeo > Opciones avanzadas > Ray tracing no nota nada.

### Comprobado: con ray tracing apagado no cambia nada

**Por código.** Con el ajuste apagado (y sin `SAVAGEWIND_RT`) no se piden las extensiones, `rtr_device_ready` sale sin cargar nada y `rtr_on()` es falso, así que:

- Las variantes de shader (`maxwell_rt_shadow`, `maxwell_rt_lb`, `maxwell_rt_refl`, `maxwell_rt_radd`) quedan a 0: las pasadas de sombra y de composición del juego se traducen igual que antes y con la misma identidad en la caché. `ShaderKey` (56 bytes) y `ShaderInfo` (2248 bytes) miden lo mismo que en `main`; el campo nuevo `rt_cap` va en el relleno y vale 0.
- En `exec.c` cada enganche está tras `rtr_on()`, `rtr_reflections()`, `rtr_pending()`, `rtr_reflect_waiting()` o `rtr_reflect_open()`, todos falsos. No se captura geometría, no se crea ninguna imagen ni buffer del trazado y no se añade ninguna pasada.
- Los enlaces nuevos de descriptores (62, 95, 96, 97) solo se miran después de las texturas propias del shader, y ningún shader sin variante los declara.
- Lo único que corre siempre es la consulta de si la gráfica soporta ray tracing (para poner las filas en gris), que no cambia el dispositivo.

**Por prueba.** Cuatro corridas ocultas alternadas, dos con un exe de `main` puro y dos con el exe con ray tracing y el ajuste apagado, misma partida, 1440p, hora fija y cielo despejado:

| | main | con el código, apagado |
|---|---|---|
| Líneas `[rt]` en el log | 0 | 0 |
| Pipelines creados al cargar | 549 / 538 | 538 / 536 |
| Frame medio | 18,23 / 18,21 ms | 18,17 / 18,16 ms |
| Pasadas del frame capturado | 165 / 163 | 165 / 167 |

Las pasadas de la escena (mapas de sombra, G-buffer, sombra diferida, composición) son las mismas, con los mismos shaders. Las que cambian entre corridas son las del mapa de entorno y las lecturas de 1x1, que también cambian entre dos corridas del mismo exe. La diferencia media entre capturas es de 8,6 a 10,9 niveles entre los dos exes y de 7,9 a 8,0 entre dos corridas del mismo: las nubes, el destello del sol y la hierba al viento no se repiten, así que la comparación píxel a píxel no distingue más que eso.

### Para seguir

Por orden:

1. **Distancia**: rehacerla como distancia desde la cámara (más allá, sombra y reflejo del juego). Hoy limita la longitud del rayo y no ahorra nada.
2. **Muestras en los reflejos**: hoy solo cuentan para las sombras.
3. **Resolución del trazado**: mitad (lo de hoy) o completa.
4. **Reflejos en superficies opacas**: metal, hielo, suelo mojado; hay que leer la rugosidad del material.
5. **Luz indirecta**.
6. Ver el menú en pantalla y juzgar a ojo muestras y distancia; medir el coste de la segunda construcción del nivel superior por frame; mirar la mancha pálida sobre la roca lejana en el lago; comprobar la sombra en movimiento.

Pruebas: `SAVAGEWIND_RT=1` con `SAVAGEWIND_RT_SHADOWS=4` y `SAVAGEWIND_RT_REFLECT=1` siguen mandando sobre los ajustes; `SAVAGEWIND_TEST_CAM="ex,ey,ez,ax,ay,az"` fija la cámara.

## Cierre del trabajo en curso: distancia, muestras, resolución, reflejos opacos y luz indirecta (2026-11-27)

Los cinco puntos de "Para seguir", hechos sobre `main` local con el lote de PRs del 27 (216738d3). Pruebas: corridas
ocultas en `player-tests/rt-final` (`rtrun.py`: Ray tracing encendido desde los ajustes, como lo hace un jugador, no
con `SAVAGEWIND_RT`; `rtsum.py` resume los tiempos entre marcas), RTX 3060, 1440p, partida del 100 %, lago de
`swr:1 x=-854.37 y=205.85 z=1901.39` mirando al horizonte con la hora congelada, y lo alto de la Torre de la Meseta.
Los valores de una misma tabla se alternan dentro de una corrida.

**Medir.** Hasta ahora el registro daba un solo tiempo para sombras y reflejos juntos, y nada del segundo trazado de
los reflejos (el de después del agua). Ahora hay marcas propias: `[rt]   sun shadows ... GPU x ms` y
`[rt]   reflections: WxH, GPU x ms at the flush, y ms again after the late draws`.

**El primer trazado de los reflejos sobraba.** Los reflejos se trazaban en el flush y otra vez tras los draws tardíos
(personajes y agua), que el juego hace cada frame; el segundo sobrescribe el primero antes de que nada lo lea. Ahora,
si el frame anterior tuvo segundo trazado, el flush no traza (`Job.defer`); un frame sin draws tardíos se queda con la
imagen del anterior. En el lago, con 4 muestras: reflejos 7,7 ms en el flush + 9,2 ms después, a 0 + 5,2 ms.

**1. Distancia** (`rt_distance`, al momento): ahora es distancia desde la cámara: Cerca 100 m, Media 300 m, Lejos toda
la vista. Más allá no se lanzan rayos y queda la sombra y el reflejo del juego; en el último 15 % se mezclan (la
máscara de sombra lleva .r = .b = 1 allí, y `rt_sh` devuelve entonces la de las cascadas). La longitud del rayo queda
fija (4000 m sombras, 6000 m reflejos). **Ahorra poco**: desde la torre, sombras 1,97 ms en Lejos frente a 1,88 en
Cerca y reflejos 1,83 frente a 1,4-1,7; un rayo hacia el sol desde el terreno lejano casi no encuentra nada que
recorrer. Lo que cuesta son los píxeles cercanos.

**2. Muestras** (`rt_samples`, al momento) ahora también en los reflejos: los rayos se reparten en el lóbulo especular
del material (el exponente del juego, 2^(brillo - 2), cuyo lóbulo baja a la mitad a cos = 0,5^(1/(e+1)); en los
personajes, por la máscara especular), con un patrón que gira cada frame y se promedia con la acumulación. El agua
(superficie casi horizontal) sigue siendo espejo, un rayo. Las superficies ásperas (brillo hasta 4: suelo, roca,
hierba, cuyo reflejo el juego toma casi entero del cubo) también un rayo: con un rayo por muestra en todo, 4 muestras
costaban 9 + 9,6 ms de reflejos. Medido en el lago: sombras 3,1 / 3,7 / 7,8 ms con 1 / 4 / 8 muestras; reflejos
5,1 ms en los tres (casi nada brillante en pantalla).

**3. Resolución** (`rt_resolution`, desde el próximo inicio): Media (lo de antes) o Completa, un rayo por píxel cada
frame. Pide reinicio porque las pasadas de composición del juego leen la imagen a su escala (`maxwell_rt_refl_full`,
parte de su identidad). Medido: reflejos 12,8 ms en Completa frente a 5,1 en Media; los reflejos del agua salen más
nítidos (`player-tests/rt-final/m4/lake_crop.png`). Las imágenes de reflejos se rehacen ahora si cambia el tamaño de la
ventana (antes se quedaban con el primero).

**4. Reflejos en superficies opacas** (`rt_opaque`): fila propia para el reflejo añadido a las clases de material sin
reflejo del juego (`maxwell_rt_radd`), separado de "Reflejos" (agua, suelo mojado y pulido, que mejoran el reflejo que
el juego ya hace). Encenderlo pide reinicio; apagarlo es inmediato (lo añadido pasa a 0). La rugosidad sale del brillo
del material (punto 2). **Visto:** en el lago y en la torre, encenderlo y apagarlo en la misma corrida cambia tan pocos
píxeles como dos capturas iguales: lo único que lo recibe son materiales de brillo alto (la forja zora, el metal de
Link), raros en estas escenas. Sigue sin haber una foto de un arma metálica reflejando algo.

**5. Luz indirecta** (`rt_indirect`, encenderla pide reinicio, apagarla es inmediato): un pase de cómputo a media
resolución, tras el segundo trazado de los reflejos (con su estructura completa), lanza 1 rayo por píxel (2 con 4 u 8
muestras) por el hemisferio de la normal, ponderado por el coseno, hasta 25 m. Lo tocado toma su color iluminado del
frame anterior, si se veía, o de la caché de color. La media, por el albedo y por una fuerza de 0,35, es lo que las
doce pasadas de composición suman al final (`maxwell_rt_gi`, enlace 98). Se acumula entre frames (10 %).

- **Solo en la sombra.** Sin más, aclaraba también la roca al sol y la imagen quedaba lavada. Ahora se pesa por la luz
  que el punto ya recibe: su color del frame anterior entre su albedo. Medido con la vista de depuración 11
  (`SAVAGEWIND_RT_REFL_DEBUG=11`, `SAVAGEWIND_RT_SHOT`), en el lago: sombra ~2, roca al sol ~4,5, hierba al sol ~8.
  Rebote entero hasta 2, nada desde 5 (`SAVAGEWIND_RT_GI_SHADE=<lo>:<hi>`).
- **Visto:** sutil. En el lago aclara la cara en sombra de las rocas junto a las soleadas; en Kakariko tiñe algo los
  farolillos con el rojo de las telas. Con fuerza 0,5 y sin el peso de sombra, una losa en sombra frente a una roca al
  sol quedaba casi tan clara como la roca (`g1/tri.png`): el valor de ahora es prudente y está puesto a ojo
  (`SAVAGEWIND_RT_GI_STRENGTH`, `SAVAGEWIND_RT_GI_RANGE`). La vista 10 muestra lo que se suma, por cuatro.
- **Coste:** +2,4 ms el frame (22,6 frente a 25,1 ms, alternando en la misma corrida, sin límite de fps). Con 4 rayos
  por píxel eran +4,5 ms.

**Coste total.** Mismo encuadre del lago, sin límite de fps: ray tracing apagado 10,6 ms (94 fps); encendido con todo
por defecto (sombras, reflejos, opacos, luz indirecta, fuera de pantalla, 4 muestras, media resolución, Lejos)
26,3 ms (38 fps). De eso: sombras 5,1 ms, reflejos + luz indirecta 8,5 ms, construcción 1,0 ms, nivel superior
0,3 ms. Dos corridas distintas, no alternadas.

**Con ray tracing apagado no cambia nada:** con `rt = 0` no hay líneas `[rt]` y el mundo carga igual; las variantes
nuevas de las pasadas del juego (resolución completa, luz indirecta) solo existen con el ajuste encendido y entran en
su identidad. `SAVAGEWIND_RT=1` sigue mandando sobre los ajustes (comprobado en el lago); la luz indirecta, en ese modo,
con `SAVAGEWIND_RT_GI=1`.

**Menú.** Filas nuevas en Vídeo > Opciones avanzadas (pantalla de opciones y F1): Reflejos en superficies opacas, Luz
indirecta con trazado de rayos y Resolución del trazado (Mitad / Completa); textos nuevos de Muestras y Distancia;
traducidos a los 13 idiomas. La barra de memoria de vídeo del F1 cuenta ahora el ray tracing (unos 820 MB de buffers,
170 MB de la caché, las imágenes).

### Sin hacer

- Ver las filas en pantalla y juzgar a ojo, jugando, muestras, distancia y la fuerza de la luz indirecta.
- Un arma metálica reflejando algo reconocible.
- La mancha pálida sobre la roca lejana del lago y la estela de la sombra en movimiento (no se han vuelto a mirar).
- El ahorro de la distancia es pequeño; si hace falta abaratar, lo que pesa son las 4 muestras de sombra por defecto
  (5,1 ms frente a 2,4 con 1) y la resolución completa.

## 0.7.3, paso 1: las luces locales descifradas (2026-12-20)

Rama `073-rt` (desde `main` e6795d92). Pregunta: de dónde sale la luz de antorchas, faroles y hogueras, y si se le
puede dar sombra trazada sin un pase propio.

**Método.** Texto traducido del fragment shader `8223c936230681b4` (`SAVAGEWIND_SAVE_MSL=1`) leído entero, y sus draws
registrados con un registro temporal (no está en el código) en una corrida oculta: Kakariko (`SAVAGEWIND_TEST_WARP=kakariko`),
22:00, cielo despejado, 1920x1080, juego 1.9.0, RTX 3060. Tres frames registrados, 63 draws en cada uno.

**Qué es.** Una luz por draw. Cada draw es una malla de volumen (864 índices, una esfera) con ese fragment shader,
sumada (blend aditivo) a un destino de 800x450 con dos capas: la 0 recibe la luz difusa y la 1 la especular. Lee la
profundidad (textura 0), un cubo (textura 1), las normales con los bits de material en .a (textura 2) y la rampa de
los personajes (textura 3).

**Constantes de la luz** (bloque del fragment shader en el enlace 4, vectores de 4 floats):

| Vector | Contenido |
|---|---|
| 0 | .x radio (m), .y 1/radio², .z alcance del cubo de sombra, .w fuerza de la sombra |
| 1, 2 | caja en mundo (mínimo, máximo) fuera de la cual la luz se apaga: la habitación |
| 3 | .rgb color por intensidad, .a tamaño de la fuente (brillo especular) |
| 4 | posición en mundo |
| 5 | posición en espacio de vista |
| 6 | .xy centro y .z caída de un recorte circular en pantalla |

El bloque del enlace 3 es el de cámara: sus vectores 7 a 9 son la matriz de vista a mundo (3x4), y el 12 lineariza la
profundidad. El shader ya reconstruye la posición del píxel en vista y en mundo, y el vector de la luz al píxel.

**Visto en Kakariko de noche:** 63 luces, radio de 1,6 a 13,4 m (la mayoría de 2 a 5 m), color naranja con la
intensidad cambiando cada frame (el parpadeo). La atenuación es una ventana por el radio: (1 - (d²/r²)²)².

**La sombra del juego.** El shader ya tiene un término de sombra: busca en el cubo (textura 1) con el vector de la luz
al píxel, y compara esa distancia con la del píxel. **En las 63 luces el cubo es uno de relleno de 3x3**: ninguna
proyecta sombra. Es lo que ven los jugadores: la luz de un farol atraviesa paredes y personajes, con o sin ray tracing.
No se ha visto todavía ninguna luz con un cubo de verdad (por mirar: santuarios, interiores, la antorcha en la mano).

**Qué significa para el paso 2.** Es el caso barato:

- La sombra trazada cabe dentro de una variante de este mismo shader: un rayo (`ray query`, que vale en un fragment
  shader) desde la posición del píxel hacia la de la luz, y su resultado ocupa el lugar del término del cubo. No hace
  falta pase propio, ni lista de luces, ni máscara por luz.
- La estructura de rayos está en ejes de mundo, relativa al origen del frame; el shader tiene el vector del píxel a
  la luz en vista y la rotación a mundo, así que origen y dirección salen de lo que ya calcula.
- Solo cuesta en los píxeles que cubre el volumen de cada luz, a 800x450. Los radios son pequeños.
- Hace falta que la estructura del frame exista antes de estos draws (hoy se construye para las sombras del sol, que
  van antes; por comprobar el orden exacto), y un enlace nuevo para ella en el set del fragment shader.
- Solo cambia el texto de este shader, y solo con ray tracing encendido: la caché de shaders de quien no lo usa queda
  igual.

**Sin hacer en este paso:** medir cuántos píxeles cubren las luces (coste real), comprobar el orden de los draws
respecto a la construcción de la estructura, y mirar un santuario y un interior.

## Sombras trazadas de lámparas y antorchas (0.7.3, paso 2)

Fila nueva en Video: **Ray-traced lamp and torch shadows** (`rt_local`, encendida por defecto dentro de ray tracing;
apagada en el preajuste Console RT). Cambia desde el próximo inicio, como las demás filas de efectos.

**Cómo.** Una variante del shader de luz local (`8223c936230681b4`), solo con ray tracing y la fila encendidos: una
función con un `ray query` y, al final de `main`, el resultado multiplica las dos salidas (difusa y especular). El rayo
sale **de la luz hacia el píxel** y no toma triángulos vistos por detrás: el farol o el brasero donde está metida la
luz se ve desde dentro y la deja salir. (La primera versión iba del píxel a la luz y paraba 0,5 m antes: los faroles
tapaban su propia luz en las fachadas.) Las mallas con prueba de alfa dejan pasar la luz. La estructura del frame
entra por su dirección en un bloque pequeño (enlace 22 del set del fragment shader) que se rellena por envío; si el
frame aún no la tiene, la luz queda como la del juego.

**Visto.** Kakariko de noche (63 luces): Link y los personajes proyectan sombra de la hoguera y de los faroles; las
fachadas con faroles quedan iluminadas igual que antes. Interior del castillo: los braseros dan sombra de su propio
pie en el suelo. Santuario: las lámparas funcionan, la estructura existe antes de estos draws en los tres sitios
(vista de prueba `SAVAGEWIND_RT_LL_DEBUG=1`: verde llega, rojo tapado, azul sin estructura; no salió azul).

**Coste (RTX 3060, 1440p).** Lago a mediodía: 45,0 fps frente a 45,2 sin la fila (ruido; casi no hay luces).
Kakariko de noche junto a la hoguera, 63 luces: 31,3 a 29,4 fps, unos 2 ms por frame. Con ray tracing apagado:
113 fps frente a 110 de la referencia, sin cambio; el texto del shader no cambia para quien no usa ray tracing ni
para quien apaga la fila.

**Límites conocidos.** Un rayo por píxel de luz a 800x450: borde duro y algo dentado. Solo proyecta sombra lo que
está en la estructura del frame (lo dibujado en la escena; máscara 1). Las luces que el juego no dibuja con este
shader no cambian. Sin mirar: la antorcha en la mano y las flechas de fuego.

Variables de prueba: `SAVAGEWIND_RT_LL` (0/1), `SAVAGEWIND_RT_LL_NEAR` (metros desde la luz donde empieza el rayo,
0,05), `SAVAGEWIND_RT_LL_MASK`, `SAVAGEWIND_RT_LL_DEBUG`.

## Luces locales en la luz indirecta y los reflejos (0.7.3, paso 3)

**Lo que ya había.** Los rayos de la luz indirecta y de los reflejos toman el color de lo que golpean de la escena
iluminada del frame anterior (o de la caché de color). Esa escena ya lleva la luz de lámparas y antorchas, y desde el
paso 2 con su sombra: las superficies iluminadas por un farol ya rebotan y ya se reflejan, sin tocar nada.

**Medido de noche (Kakariko, 22:00).** El rebote existe pero casi no se ve: la vista de prueba de la luz indirecta
(lo que se suma, por 4) sale casi negra; hay que multiplicarla por 48 para ver un halo junto a la hoguera y en los
banderines. Motivo: la fuerza del rebote (0,35) está ajustada a superficies al sol, y una zona iluminada por un farol
es pequeña y mucho más débil. Subir la fuerza solo de noche es una decisión de aspecto, no hecha aquí.

**Lo que faltaba y se añade: la fuente de la luz en los reflejos.** Una llama se dibuja con mezcla y no está en la
estructura de rayos: una hoguera, una antorcha o una lámpara abierta no tenían reflejo. Ahora cada draw del pase de
luces locales deja su luz en una lista del frame (hasta 64: posición, alcance, color), que los pases de reflejos
reciben en un buffer (enlace 10). El rayo de reflejo suma, para cada luz que pasa cerca antes de golpear algo, una
bola suave del tono de la luz, de 10 a 40 cm según su alcance. Una lámpara dentro de su carcasa queda detrás del golpe
en la carcasa y no suma (la carcasa ya se reflejaba). El color del bloque es la potencia de la luz (decenas de miles)
y su tamaño de fuente un centímetro: no sirven tal cual, por eso el brillo es fijo (4 en unidades de la escena) con
el tono de la luz.

**Visto.** Con una luz de prueba (`SAVAGEWIND_RT_LL_TEST=20:-1:6`, sin llama dibujada) en el lago de la Meseta de
noche: su reflejo naranja en el agua, roto por las ondas; sin la lista (`SAVAGEWIND_RT_LL_GLOW=0`) no está. Las 63
luces reales de Kakariko llegan a la lista (posiciones registradas). **No visto:** una llama real reflejada en agua;
no encontré en Kakariko un encuadre con agua quieta junto a una llama (el estanque de la estatua queda tapado).

**Coste (RTX 3060, 1440p, Kakariko de noche, 63 luces).** 31,5 fps con y sin la lista; reflejos 7,8 ms en ambos.

Variables de prueba: `SAVAGEWIND_RT_LL_GLOW` (brillo, 0 lo quita), `SAVAGEWIND_RT_LL_TEST=<delante>:<arriba>:<lado>`.

## Bordes suaves en las sombras de lámparas: medido, sin activar (0.7.3, paso 4, inicio)

Dos variables de prueba: `SAVAGEWIND_RT_LL_RAYS=<1..16>` (rayos por píxel del pase de luces) y
`SAVAGEWIND_RT_LL_SIZE=<m>` (radio del disco alrededor de la luz del que salen). Por defecto 1 rayo desde la luz
misma: el aspecto del paso 2, sin cambio.

Medido en Kakariko de noche (63 luces, RTX 3060, 1440p):

| Rayos | Disco | fps | Aspecto |
|---|---|---|---|
| 1 | 0 | 31,4 | borde duro (lo que hay) |
| 4 | 0,12 m | 26,3 (+6 ms) | borde suave, poco visible con el parpadeo de la hoguera |
| 8 | 0,12 m | 21,0 (+16 ms) | igual, más caro |
| 1 | 0,12 / 0,3 m | sin cambio medible | **punteado fijo** junto a los troncos de la hoguera y donde algo tapa la luz de cerca |

Conclusión: el rayo único disperso es gratis pero necesita filtro; cuatro rayos son demasiado caros para lo que
dan. El pase de luces suma cada luz directamente en la imagen iluminada, así que no hay una máscara que filtrar:
el filtro tendría que ser el temporal del juego (TAA/FSR), girando el patrón cada frame, y solo vale con él
encendido. Pendiente de decidir con el filtro de ruido del paso 4.

Con el disco distinto de 0 el patrón gira ahora en cada frame (#1951). Visto en la hoguera de Kakariko (22:00, RTX 3060,
1440p, FSR 3, un rayo, discos de 0,12 y 0,3 m): el punteado fijo pasa a ser un grano fino, que con 0,3 m aún se nota.
Con el disco a 0 (lo que hay) el texto de los shaders no cambia.

Otras comprobaciones de esta ronda:

- **RT apagado, misma imagen:** el texto traducido del shader de luces (`8223c936230681b4`) es idéntico byte a byte
  entre la build de `main` y esta rama con RT apagado, y también con RT encendido y la fila de sombras de lámparas
  apagada. La comparación píxel a píxel no decide: dos pasadas de la *misma* build difieren en la mitad de los
  píxeles (animación y antialiasing), y `main` contra la rama difiere lo mismo (media 1,4–2,7 de 255 en ambos casos).
- **Rebote nocturno a ×1, ×4 y ×12** (`SAVAGEWIND_RT_GI_STRENGTH=0.35 / 1.4 / 4.2`): incluso a ×12 el cambio es
  pequeño (brillo medio 22,8 → 24,4 de 255): de noche el rebote tiene poco de donde sacar luz.
- **Luz en la mano:** una espada ígnea desenvainada ilumina como luz local y recibe las sombras trazadas. La
  antorcha no se pudo probar así (bolsa de armas llena en la partida de prueba) ni la flecha de fuego.

## Un rayo por píxel por defecto (0.7.3, paso 4)

**Medido antes de tocar el filtro** (RTX 3060, 1440p, turno de medida, partida de prueba):

| Lugar | RT apagado | 1 rayo | 2 rayos | 4 rayos | 8 rayos |
|---|---|---|---|---|---|
| Lago de la Meseta, mediodía | ~112 fps | 62,4 fps | — | 52,1 fps | — |
| Kakariko, 10:00 | 114 fps | 47,9 fps | 44,0 fps | 36,3 fps | 29,2 fps |

En Kakariko, de 4 a 1 rayo: sombras del sol 9,5 → 3,2 ms; reflejos + luz indirecta 8,9 → 6,4 ms. En el lago:
sombras 3,5 → 1,35 ms, reflejos + indirecta 7,4 → 6,0 ms (la luz indirecta sola son 3,3 ms).

**Calidad, lado a lado (1 contra 4 rayos):** en quieto no se distinguen (lago y Kakariko: bordes de sombra, sombras
de árbol sobre hierba, fachada, reflejo del agua). Girando la cámara y corriendo, tampoco hay ruido nuevo: el borde
de la sombra de Link en carrera sale algo dentado *en los dos* (la máscara va a media resolución). Con la
acumulación entre frames apagada (`SAVAGEWIND_RT_SHADOW_ACCUM=0`, lo que se ve en una zona recién aparecida) el
borde de 1 rayo sale igual de limpio: el filtro espacial 5x5 basta para las penumbras de este tamaño de sol.

**Conclusión:** el filtro que ya había aguanta 1 rayo; no hacía falta uno nuevo para esto. Lo que cambia es el valor:
el ajuste por defecto de «Ray tracing samples» pasa de 4 a 1 y el perfil High RT de 2 a 1. Savage RT sigue en 8
(decisión del dueño: a 8 rayos Kakariko va a 29 fps y no se ve mejor). Quien ya tenga un valor guardado lo conserva.

**No visto:** lluvia (la previsión se fijó pero no llegó a llover en la pasada), reflejos en metal rugoso de cerca,
vídeo en movimiento (solo capturas durante el movimiento), AMD/Intel/Deck.

Idea para Ultra (no hecha): bordes suaves en las sombras de lámparas con un rayo disperso cuyo patrón gire cada frame
y lo limpie el antialiasing temporal; sin TAA/FSR deja punteado.

## Ajustes guardados y rendimiento de la traza tardía (0.7.3, después del paso 4)

**settings_version 9.** El menú escribe todas las claves, así que un archivo de 0.7.2 ya trae `rt_samples` aunque el
jugador no lo tocara, y no trae `rt_local`. Los archivos anteriores se pasan una vez: Console RT tal como era conserva
las sombras de lámparas apagadas, High RT tal como era (2 rayos) pasa a 1 con el perfil, y en el resto el valor por
defecto antiguo (4 rayos) pasa a 1. Lo demás se queda, también los 8 de Savage RT.

**8 contra 1 rayo** (Kakariko de día y con lluvia, lago; quieto, girando, corriendo): sin diferencia visible, tampoco
en el suelo mojado. Kakariko: 29 fps a 8 rayos, 47–49 a 1. Savage RT sigue en 8 hasta que decida el dueño.

**Dónde iba el tiempo a 1 rayo (lago, RTX 3060, 1440p, traza tardía 5,5–6,0 ms):** reflejos 2,3 ms, caché de color de
lo que está fuera de pantalla 2,1 ms, luz indirecta 0,9–1,4 ms. La «segunda traza» de los reflejos ya no existía: la
primera se salta cuando el frame anterior tuvo traza tardía (0,00 ms en el registro).

Dos cambios, misma imagen:

- **Caché de color:** el pase lanzaba, por cada píxel, un rayo desde la cámara a través de toda la escena para saber
  qué triángulo se ve. Ahora solo el tramo junto al punto que ya da el buffer de profundidad (±1,2 %). Comprobado
  mirando al agua hacia abajo: los acantilados y árboles fuera de pantalla siguen reflejados, y sin la caché no.
- **Luz indirecta:** no se lanza rayo donde la superficie no toma nada del rebote (al sol, el peso ya era 0).
  Resultado idéntico por construcción; ahorra poco (≈0,5 ms).

| Lugar (día) | RT apagado | 0.7.2 (4 rayos) | 1 rayo | 1 rayo + estos cambios |
|---|---|---|---|---|
| Lago de la Meseta | 135 fps | 52,1 | 62,4 | 68,4 |
| Kakariko | 110 fps | 36,3 | 47,9 | 48,6 |

Kakariko de noche (63 luces): 31,4 fps a 4 rayos, 41,5 a 1 rayo.

**Visto de paso:** con un cetro de fuego en la mano, su luz roja llena la sombra de Link al sol. Pasa igual con RT
apagado (es la luz del juego); con RT la sombra trazada es más oscura debajo y el relleno se ve más vivo.

**Lo que queda por ganar:** en Kakariko el coste está en las sombras del sol (2,5–3,2 ms a 1 rayo, con un segundo
rayo corto por píxel iluminado) y en los reflejos; la caché ahí pesa menos.

## Sombras del sol: un rayo en vez de dos (0.7.3)

Cada píxel iluminado lanzaba un segundo rayo corto para saber si había un proyector más cerca de donde empiezan los
rayos (las botas sobre el suelo, #1240). Ahora el rayo principal sale desde la superficie y lo que encuentra antes de
ese punto cuenta como «cerca»; solo si el primer impacto cae ahí se lanza otro rayo desde el punto de siempre. El
modo 0 (solo mallas sin alpha test) conserva el rayo corto aparte.

RTX 3060, 1440p, 1 rayo, misma tanda contra la build anterior: máscara en Kakariko 2,45 → 1,98 ms (48,5 → 49,4 fps),
lago 1,33 → 0,96 ms (68,3 → 68,7 fps). Sin diferencia visible en la sombra de Link sobre roca y hierba (quieto,
corriendo, escalando); el contacto de los pies en suelo llano no se llegó a encuadrar.

**8 / 1 / 8 en una sola pasada** (Kakariko, 10:00 fija, despejado): alternando 8, 1, 8, 1, 8, 1 rayos cada 2,5 s, la
escena pasa de sol a sombra por una nube entre la segunda y la cuarta foto y se queda así: la sombra no sigue al
ajuste. Con la hora fija las nubes siguen moviéndose, así que dos fotos de tandas distintas no sirven de prueba.

## Oclusión ambiental trazada (0.7.3, paso 5a)

Fila nueva: Vídeo > Oclusión ambiental con trazado de rayos (`rt_ao`, apagada por defecto y fuera de los perfiles; al
encenderla, desde el próximo inicio; apagarla es al momento). No tiene pase propio: sale del rayo que la luz
indirecta ya lanza desde cada píxel de su imagen a media resolución.

- Cada rayo que choca suma oclusión según lo cerca que choca: toda hasta un tercio de 1,5 m, nada a partir de 1,5 m.
- Donde la luz indirecta no lanzaba rayo (píxeles al sol, o la fila de luz indirecta apagada) se lanza uno corto, de
  1,5 m, solo para la oclusión. Al sol cuenta la mitad.
- El resultado va en el canal alfa de la imagen de luz indirecta, que nadie leía, y pasa por su mismo filtro temporal.
  Los doce pases de composición que sumaban esa luz hacen `c0 * (1 - a) + luz`. Su texto solo cambia con la fila
  encendida al inicio (identificador «rtgiA» en vez de «rtgi1»); con el trazado apagado nada cambia.
- Con solo la oclusión encendida el pase corre sin luz (bit 19 del modo); con cualquiera de las dos filas encendida
  al inicio, la otra se puede encender sin reiniciar. Bit 23 del modo del pase: oclusión apagada desde el inicio.
- Pruebas: `SAVAGEWIND_RT_AO=<fuerza>` (0,7 la de la fila), `SAVAGEWIND_RT_AO_RANGE` (1,5), `SAVAGEWIND_RT_AO_SUN` (0,5).

La oclusión del juego (HBAO a 400x225) no se toca: las dos filas son independientes. Visto en Kakariko alternando
las cuatro combinaciones en una misma pasada: la del juego apenas oscurece hierba y copas; la trazada añade la
sombra de contacto bajo Link y los personajes, los aleros, las bases de muros y postes y el interior de las copas.
Juntas no se ve doble oscurecimiento molesto. Las copas de los árboles se oscurecen bastante (las hojas cuentan
como planos enteros para estos rayos): es lo primero que bajar si se ve excesivo.

RTX 3060, 1440p, 1 rayo, alternando la fila en vivo: lago al mediodía, traza tardía 4,8 ms con y sin ella (61 fps);
Kakariko al mediodía, fotograma de GPU unos 0,3 ms más (45,5 fps con y sin ella); Kakariko de noche, unos 0,3 ms
(38,3 fps con y sin ella). Sin probar: AMD, Intel, Deck, interiores y santuarios.

## El faro de la Moto Maestra con sombras trazadas (0.7.3)

**Cómo lo dibuja el juego** (visto con el volcado de un frame y `skipfs`, de noche en Kakariko y en la Meseta). El
faro solo se enciende con Link montado. Es **un** draw del mismo pase de luces locales (el volumen esférico de 864
índices, sumado al búfer de luz de 800x450 y dos capas), pero con un fragment shader propio, `02e887b03c98606b`: un
cono calculado en el espacio de la cámara (el sitio de la luz es la fila 6 de su bloque, el eje la fila 7), que lee
la profundidad y las normales y **no tiene ningún término de sombra**: la luz atraviesa postes, árboles y personajes.
Saltarse ese shader quita el haz entero. Con la moto aparecen además dos luces pequeñas (`305e1d8c0c7ef754`, las
partes que brillan); saltárselas no cambia nada que se vea en el suelo. El paso 2 solo tocaba `8223c936230681b4`,
así que el faro no tenía sombras de ningún tipo.

**Cómo.** Una segunda clase en `maxwell_rt_ll_pass` (2: la luz de foco), con la fila **Ray-traced lamp and torch
shadows** y ray tracing encendidos: el rayo sale de la lámpara hacia el píxel, como el de las lámparas, con el píxel
y la luz tomados del espacio de la cámara y llevados al del mundo con las filas 7 a 9 del bloque de la cámara. Dos
diferencias: solo se traza donde el shader iluminó algo (el volumen cubre también lo que queda detrás del foco), y el
rayo empieza a 1,2 m de la lámpara, para que el cuerno y la rueda delantera de la propia moto, justo delante, no
tapen el haz. Tiene su propia identidad de shader (`rtllS1`); el texto de la variante de lámparas no cambia.

De paso: apagar la fila con el juego en marcha ya hace efecto (el bloque dice a las variantes que no hay estructura
y toman todos los rayos como libres); encenderla sigue pidiendo el próximo inicio.

**Visto** (Kakariko, 22:00, RTX 3060, 1440p, la fila encendida y apagada en la misma partida): con el foco hacia la
pared del fondo, los postes, la valla y las banderas proyectan sombra nítida en la roca; apagada, la pared queda lisa.
De lado y por detrás, la mancha del haz en el suelo junto a la moto es igual con y sin: ni la moto ni Link lo tapan.
En marcha el haz y sus sombras siguen a la moto sin saltos visibles en las capturas. Con 3 m de arranque en vez de
1,2 no vi diferencia en esas vistas.

**Coste (RTX 3060, 1440p, en la moto junto a la hoguera de Kakariko, 22:00, capturas de `gpuprof` alternando la
fila).** El pase de luces locales: 1,60 ms con la fila (tres capturas), 1,12 ms con la sombra del faro fuera
(`SAVAGEWIND_RT_LL_SPOT=0`) y 0,11–0,24 ms sin la fila. El faro solo cuesta, pues, unos 0,5 ms, y solo con Link montado.

**Sin hacer / sin mirar.** El reflejo del faro en agua y suelo mojado (lo iluminado entra en los reflejos por el
color de pantalla, como cualquier otra luz; no lo fotografié). El borde es duro, un rayo por píxel de luz, como el
de las lámparas. Lo que está a menos de 1,2 m de la lámpara no da sombra. La hierba no está en la estructura y no
da sombra. Las otras luces del pase que el juego dibuja sin sombra (`3bced7d30eab6c0f`, de 26 a 44 por frame) siguen
como en el juego. AMD, Intel y Deck sin probar.

Variables de prueba: `SAVAGEWIND_RT_LL_SPOT=0` (el faro como lo dibuja el juego), `SAVAGEWIND_RT_LL_SPOT_NEAR`
(metros), y `SAVAGEWIND_RT_LL_DEBUG` vale también para el faro.

## Colores de las luces (0.7.3)

Vídeo > Color > Colores de las luces: un color por clase de luz, no por lámpara. Apagado por defecto (los colores del
juego, exactos); cambia en vivo, sin reinicio y sin tocar la partida. Código: `runtime/light_colour.c`.

Las clases y cómo se distinguen (todo leído de los bloques de constantes del pase de luces locales, fs
`8223c936230681b4` y `3bced7d30eab6c0f`, que es la misma luz sin término de sombra):

| Clase | Cómo se reconoce | Qué cambia |
|---|---|---|
| Lámparas y faroles | los colores de la tabla de abajo (`LIGHT_LAMP_COLOURS`) | la luz que proyectan |
| Antorchas y hogueras | color exactamente 1 : 0,36 : 0,032 (hogueras y antorchas fijas) | la luz, la llama (fs `388a7c70d0588920`) y las chispas (`96e5acd9d80fd208`, `9e1d04f9b7b5ced3`) |
| Faro de la moto | su propio shader (`02e887b03c98606b`) | la luz del faro |

Los colores de las lámparas (verde y azul respecto al rojo; 1.9.0, a las 22:00). Cada luz se emparejó con el objeto que
el mapa pone ahí; ninguna otra luz tuvo uno de estos colores, y la más cercana es la de las luciérnagas (0,786 : 0,087):

| Color | Luces distintas | Dónde |
|---|---|---|
| 1 : 0,5 : 0,2 | 151 | Kakariko, Lurelin, Ciudad Goron |
| 1 : 0,78 : 0,4 | 131 | Rito, laboratorio de Akkala |
| 1 : 0,65 : 0,35 | 99 | Hateno y su laboratorio |
| 1 : 0,65 : 0,25 | 91 | Ciudadela Gerudo y su bazar |
| 1 : 0,8 : 0,4 | 90 | Tarrey (63); las habas luminosas del Gran Árbol Deku (27) |
| 1 : 0,55 : 0,1 | 72 | postas |
| 1 : 0,8 : 0,1 | 47 | guarida del clan Yiga (44), Ciudad Goron (3) |
| 1 : 0,6 : 0,2 | 11 | Ciudad Goron |
| 1 : 0,695–0,707 : 0,29–0,3175 | cambia | faroles que lleva la gente, la tienda de Kilton |

Las lámparas de los zora son azules (1 : 2,43 : 2,86) y se quedan. Las antorchas de pie de Kakariko, Gerudo y Lurelin
oscilan entre 0,30 : 0,15 y 0,36 : 0,06, como la flecha de fuego, y por eso siguen con el color del juego.

Cualquier otra luz se queda como en el juego: en el registro de una pasada por Kakariko aparecen, con otras
proporciones, el estallido de una flecha de fuego y la hierba que arde (0,30–0,36 : 0,06–0,15, cambiante), luciérnagas
(0,79–0,84 : 0,09–0,18), la bomba remota (azul) y otras. La regla es «en caso de
duda, el color del juego»: una primera versión que tomaba toda luz cálida teñía de azul la luz de una flecha de fuego
cuyas llamas seguían naranjas.

- La luz: una matriz 3x3 por clase. La parte naranja del color se cambia por el color elegido y el blanco se queda
  blanco. (Una rotación de tono llevaba el rojo a magenta.)
- La llama: sus valores están muy por encima de 1 y su centro pálido sale de que el segundo canal también satura. La
  ventaja del canal mayor toma el color elegido y la parte del canal medio se queda casi blanca: centro pálido, borde
  del color. La palidez es una constante, `LIGHT_FLAME_PALE` (0,6), que el shader lee del bloque.
- Un píxel que no es cálido no se toca: una llama azul conserva su color.
- Con trazado de rayos: las sombras, la luz rebotada y los reflejos parten de la luz ya teñida; la bola de la lámpara
  en los reflejos trazados se tiñe con la misma regla (`light_colour_apply`).

Mostrado en juego (RTX 3060, Kakariko a las 22:00, hojas en `073\rt\luces-color`): rojo, azul, cian, verde y morado,
sin y con trazado de rayos; flecha de fuego y bomba; faroles y antorchas de cerca.

No siguen el color, y la ayuda de la opción lo dice: las brasas de los troncos (un material, no identificado), el
cristal de los faroles grandes, los faroles de papel y las ventanas (materiales), los fuegos con otra proporción de
color, y el reflejo de las llamas en el agua sin reflejos trazados.

El faro de la moto se vio en rojo, azul, cian, verde y morado (`7-faro-de-la-moto.png`). Un color de la lista dibuja
siempre el suyo: su tono y saturación salen de la tabla, y los del ajuste solo cuentan para «Personalizado» (un
archivo editado a mano con un color de la lista y otro tono al lado dibujaba ese otro tono; hay prueba en
`tests/test_pc_settings.c`).

Sin ver: la antorcha en la mano, el fuego de enemigos, la lava, y cómo convive
con LUT, gradación y HDR (el cambio se hace antes de todos ellos, en la luz lineal de la escena). Los shaders de llama
y chispas son de efectos genéricos: otro efecto cálido dibujado con ellos tomaría el color; en las pasadas, las llamas
de la flecha de fuego y de la hierba no lo tomaron.

Coste (RTX 3060, 1440p, Kakariko a las 22:00 sin trazado de rayos, capturas de `gpuprof`; los shaders como eran, con
`SAVAGEWIND_LC_FS=off`, contra los nuevos, alternando partidas):

| | Pase de luces locales | Pases de efectos (llamas) | Fotograma |
|---|---|---|---|
| Shaders como eran (8 capturas) | 0,180 ms | 0,154 ms | 12,0 ms |
| Nuevos, colores del juego (8) | 0,180 ms | 0,158 ms | 12,0 ms |
| Nuevos, lámparas y fuegos en azul (8) | 0,186 ms | 0,17 ms | 12,1 ms |

Es decir, nada medible con la opción sin tocar y unas centésimas de milisegundo con un color elegido; la diferencia del
fotograma entero queda dentro del ruido entre capturas (±0,4 ms). El bloque de matrices se construye solo cuando cambia
un ajuste (`light_colour_serial`). El texto de esos shaders cambia para todos (una decena de shaders se recompilan una
vez).

## Trazado de caminos: qué se probó y qué falta (0.7.3, sin código en el juego)

**Acumular el fotograma terminado no sirve (mostrado).** 256 capturas con la cámara quieta en Kakariko, de noche y a
mediodía, con los rayos de serie y con uno, promediadas en luz lineal a 1, 16, 64 y 256 muestras. Un solo fotograma
ya no tiene ruido visible (los filtros lo esconden); la diferencia media entre un fotograma y el promedio de 256 es
de 3 a 3,5 sobre 255 de noche y de 5 a 9 a mediodía, y casi toda es movimiento. El promedio emborrona la llama, el
humo, la hierba y a los aldeanos: una exposición larga, no una imagen más limpia. El mundo no se para con la cámara.

**Coste bruto de los rayos de rebote (medido, RTX 3060, Kakariko a mediodía, sin reescalado).** Rayos sin sombrear:
uno en coseno desde la normal del G-buffer y el siguiente desde cada impacto; el camino acaba en el cielo. Trazados a
media resolución en cada eje (una cuarta parte de los píxeles). Una pasada cada uno, ±1 ms.

| Salida | Píxeles trazados | 1 rayo | 2 rayos | 4 rayos |
|---|---|---|---|---|
| 1440p | 1280x720 | +2,9 ms | +3,6 ms | +6,5 ms |
| 1080p | 960x540 | +1,6 ms | +3,4 ms | +6,4 ms |

Unos 3 ms por rayo de rebote y megapíxel, solo los rayos. Un camino real añade un rayo de sombra al sol por rebote,
el muestreo de las lámparas y un filtro. A resolución completa en 1440p es cuatro veces más: 12 ms solo para los
rayos del primer rebote. En una 3060, tiempo real solo a media resolución, con un rebote y un filtro: lo que ya es
la luz indirecta.

**Lo que falta para un trazador de verdad.** En un impacto fuera de pantalla hoy solo hay el color ya iluminado de la
caché de color (CC_K = 4 celdas de 4 bytes por triángulo). Para un segundo rebote hace falta, en cada impacto:

- *Albedo.* Una segunda caché con la misma forma e índice que la de color, llenada igual (un rayo por píxel alterno
  que encuentra su triángulo) pero leyendo el objetivo de albedo del fotograma en vez del color iluminado, sin
  reproyección. 16 bytes por triángulo: unos 16 MB por millón de triángulos (la estructura ocupa 77 MB con un
  millón). El alfa del albedo (brillo) cabe en los bits libres.
- *Normal.* La geométrica del triángulo, con la extensión de Vulkan que devuelve los vértices del triángulo impactado
  (VK_KHR_ray_tracing_position_fetch; las estructuras se construyen con el permiso de acceso a datos, algo más de
  memoria) o, sin ella, dos bytes de normal en octaedro por triángulo escritos al construir la malla. Sin normales
  suavizadas: se notará en las formas redondas a un rebote, poco a dos.
- *Sol y cielo en unidades del juego.* La dirección del sol ya la tenemos; su color y el del cielo hay que leerlos de
  los bloques de uniformes del juego (por localizar). Hoy color iluminado / albedo da 2 en sombra y de 4,5 a 8 al sol.
- *El aspecto.* La luz del juego va por rampas (toon); un estimador físico da otra imagen. Habría que aplicar la rampa
  del juego al resultado del primer rebote, o limitar el trazador a la luz indirecta y dejar la directa al juego.
- *Un mundo quieto* para acumular en modo foto: parar efectos, viento y animaciones desde nuestro lado (por estudiar).

Trabajo estimado: caché de albedo 2 días, normales 1 o 2, sol y cielo 1 o 2, el paso de caminos con acumulación 2 o 3,
aspecto y ajuste 3 o más. Unas dos semanas con riesgo en el aspecto. Recomendación: después de 0.7.3.

Fuentes: Kajiya, «The Rendering Equation» (1986), para el estimador; la documentación de Khronos de las extensiones
de Vulkan citadas. Ningún código de terceros.

## Rayos de reflejo solo donde algo refleja (0.7.3, paso 5b)

Antes cada píxel con normal trazaba un rayo de reflejo. Ahora solo lo trazan el agua (superficies a nivel), los
materiales con brillo 3 o más y el metal de los personajes por su máscara especular. Suelo, roca, hierba y corteza
(brillo 0 a 2) conservan el reflejo del propio juego: sus consultas borrosas no tomaban casi nada del trazado.

- **Mostrado** (RTX 3060, Kakariko, 1440p sin reescalado, reflejos a 1280x720): pares con la misma cámara en la misma
  partida, alternando cada 240 fotogramas «todos los rayos» y «solo donde algo refleja». Mediodía despejado (plaza y
  suelo con estanque) y lluvia (tres cámaras, con el brillo de los faroles en el suelo mojado): ninguna diferencia
  fuera de lo que se mueve (niebla, hierba, llama, animales). El estanque refleja igual de día y de noche.
- **Coste medido:** la pasada de reflejos baja de 7,8 a 6,0-6,1 ms (31,1 a 32,8 fps en esa escena pesada). Con el
  umbral en brillo 4 ahorra lo mismo (6,1 ms), así que queda el más prudente.
- Solo cambia el sombreador de cómputo de reflejos: los sombreadores del juego y las cachés de los jugadores no se
  tocan; con ray tracing apagado nada cambia.
- **Sin ver:** santuarios y castillo por dentro (piedra pulida: brillo por comprobar), nieve y hielo, vídeo en
  movimiento, AMD/Intel/Deck.

## «Calidad foto» con la cámara quieta: medido, sin construir (0.7.3)

Las mismas cámaras quietas en Kakariko (plaza, estanque y un farol de cerca; mediodía y 22:00) con los ajustes de
serie (1 rayo, reflejos a media resolución) y con todo subido: 8 rayos, reflejos a resolución completa, luz indirecta
a 50 m y 8 rayos por lámpara. **Mostrado:** ninguna diferencia que un jugador vería, ni en la imagen entera ni en
recortes ampliados; lo que cambia es lo que se mueve. **Coste** (RTX 3060, 1440p sin reescalado): de 44 a 16 fps;
los reflejos pasan de 5,1 a 11,4 ms y las sombras del sol con 8 rayos de 1,6 a 10,8-18 ms. No se construye el
interruptor: los filtros ya dejan limpio el fotograma de serie.

Nota de pruebas: `rt_resolution` se guarda como 0 o 1 en el archivo de ajustes; escribir `full` a mano se lee como 0
(media). El menú escribe el número, así que a los jugadores no les afecta.

### La antorcha en la mano: su luz también sigue el color (0.8.0, #1950)

En 0.7.3 la llama seguía el color y su luz no. Lo que sigue se midió entonces, con una corrección: **el tamaño de fuente
no sirve para reconocerla**. No es fijo en 0,100: el juego lo baja con la distancia de la cámara (0,100 a 3,8 m,
0,087 a 5,8 m, 0,057 a 6,9 m y 0,029 a 8,4 m; el de la hoguera también baja). Con esa condición la luz
pasaba del color elegido al naranja al girar la cámara. Quedan la proporción del color, el alcance y el sitio respecto a
Link, y con la altura mínima de 1,8 m también se reconoce la luz pequeña (la flecha montada está a 1,5 m).

Las luces de este sombreador no van a la lista de los reflejos trazados: tiene 64 sitios y Kakariko de noche ya manda 63
de las otras; con las dos juntas son de 93 a 110 y de 13 a 18 lámparas se quedaban fuera.

**Medido** (cada fotograma registrado, Kakariko de noche). La antorcha encendida en la mano son dos luces del
sombreador sin término de sombra, con el color parpadeante 1 : 0,30-0,36 : 0,06-0,15 y tamaño de fuente 0,100: una
grande con alcance de 10,8 a 13 m y una pequeña de 4,2 a 5 m, siempre a 0,2-0,7 m de Link en horizontal y de 2,0 a
2,8 m sobre sus pies, también mientras camina 24 m. La flecha de fuego usa el mismo sombreador, color y tamaño:
montada en el arco está junto a Link, a 1,5 m de altura, con alcance de 6 a 8 m; al estallar da un destello a ras de
suelo con alcance de hasta 23,5 m durante unos fotogramas y luego una bola a 2 m de altura con alcance de 8 a 9,9 m
durante unos 90 fotogramas. El cetro de fuego a la espalda es un rojo fijo, 1 : 0,119 : 0,015, alcance 4,2 m.

Ni el color, ni el tamaño, ni el alcance solos separan la antorcha de la flecha. Las dos claves juntas sí, en todo
lo registrado: alcance de 10 m o más **y** a menos de 1,2 m de Link en horizontal **y** entre 1,8 y 3,2 m sobre sus
pies. En 0.7.3 no se construyó: la posición de Link sale de las celdas de control y el bloque de colores solo se
reconstruye cuando cambia un ajuste; haría falta leerla en el lado del dibujado y escribirla cada fotograma (un día
de trabajo, con sus casos: Link cargando, escenas). Para 0.7.3 la ayuda de la fila lo dice: la antorcha que se
lleva en la mano cambia su llama, no su luz. Sin ver: un incendio grande de hierba, madera ardiendo, la antorcha de
un enemigo.

### Más rayos en movimiento: mirado, sin perfil nuevo (0.7.3)

**Visto**: con los ajustes de serie (1 rayo, reflejos a media resolución) no aparecen ruido, estelas ni manchas
caminando ni justo después de un giro, de día y de noche, en Kakariko. La comparación con todo subido (8 rayos,
reflejos a resolución completa, 50 m de luz indirecta, 8 rayos por lámpara) es débil: son dos arranques, las
posiciones no coinciden y las fotos no se tomaron durante el giro. No se construyó el perfil «Ultra RT» (Savage RT
más la oclusión ambiental trazada): esa fila cuesta unos 0,3 ms, poco para un perfil propio; sigue apagada por
defecto para quien la quiera.

## El farol que no alumbraba: su propia carcasa (0.7.3)

Con las sombras trazadas de lámparas y antorchas, los faroles de pared (una casa de Hateno por dentro, de noche)
dejaban de alumbrar: toda su luz quedaba parada (vista de depuración, todo rojo). Causa, vista: el rayo sale de la
luz, que está dentro del farol; primero topa con su cristal (un dibujo que brilla y de dos caras, así que la regla
de las caras traseras no lo deja salir) y, quitado el cristal, con su carcasa de metal (sólida, de una cara, mirando
a la luz).

Lo que no sirvió, probado: empezar el rayo a 0,4 m (pasaría la pared de la que cuelga el farol); cerca de la luz
contar solo las mallas sólidas (la carcasa corta la luz en cuña); tomar por carcasa lo que se encuentra en el sentido
opuesto al píxel (rayas por los barrotes); cerca nada y lejos las dos caras (corta la cara lejana de la carcasa).

La regla que quedó:

- Una malla es «sólida» (máscara 8 de su instancia) si se dibuja con una sola cara y no brilla (no escribe el búfer
  de luz, objetivo 5) y no es la carcasa de una luz.
- Carcasa de una luz: cada pasada lanza, por cada luz del fotograma, dos rayos opuestos por cada eje (6 en total,
  0,4 m, solo mallas sólidas); si los dos de un eje dan con la misma malla, la luz está dentro de ella. Una pared
  está a un solo lado. El resultado se lee con los de la pasada y vale 30 fotogramas.
- El rayo de cada píxel va en dos tramos: hasta 0,4 m de la luz solo lo paran las mallas sólidas; más allá, todas,
  como antes.

Visto (arreglo frente a hoy y a RT apagado, 2560x1440, 21:00-22:00): los faroles de pared de Hateno vuelven a alumbrar
como sin RT; Kakariko (hoguera, antorchas, casas), el establo del humedal y un santuario se ven igual que hoy. En la
vista de depuración, desde fuera de la casa por tres lados, no entra luz por las paredes (los píxeles verdes fuera
solo cambian junto a los faroles exteriores de la puerta). En seis fotos tomadas durante un giro no se vio fallo (prueba débil). No se
escenificaron: dos faroles pegados, algo fino junto a un farol, un objeto en la mano junto a uno.

Coste, medido con arranques alternados (2 y 2): Hateno dentro +1,7 a +2,4 ms; Kakariko de noche +0,7 a +1,1 ms. Es
el segundo tramo del rayo; buscar las carcasas (6 rayos por luz) no se nota. La primera versión, que buscaba la
carcasa en cada píxel, costaba +5,5 a +9,5 ms en esa casa. Con las sombras de lámparas apagadas no cambia nada. El
sombreador de las luces locales cambia de texto: se vuelve a compilar una vez (solo ese).

La luz rebotada y los reflejos toman el color de la pantalla ya iluminada, así que siguen al arreglo sin más (leído).

Variable de prueba: `SAVAGEWIND_RT_LL_OWN` (metros del tramo cercano; 0: como antes, todas las mallas).
