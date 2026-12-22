/* The menus' language (language = in the settings): English in the code, looked up here for the
 * others. A text with no line here is shown in English. */
#include "frontend.h"

#include <SDL.h>
#include <stdio.h>
#include <string.h>

#include "port/port.h"

typedef struct {
    const char *en, *es;
} Line;

static const Line kLines[] = {
    /* the launcher */
    {"Start Game", "Iniciar juego"},
    {"Select ROM...", "Elegir ROM..."},
    {"Change ROM...", "Cambiar ROM..."},
    {"Settings", "Configuración"},
    {"Exit", "Salir"},
    {"Language", "Idioma"},
    {"ROM: none selected", "ROM: ninguna elegida"},
    {"Checking...", "Comprobando..."},
    {"ROM check", "Comprobación de la ROM"},
    {"Checking the ROM...", "Comprobando la ROM..."},
    {"Cancel", "Cancelar"},
    {"OK", "Aceptar"},
    {"Use it anyway", "Usarla igualmente"},
    {"Choose another", "Elegir otra"},
    {"ROM path", "Ruta de la ROM"},
    {"No file dialog was found (zenity or kdialog). Type the path of your Radiant Historia (USA) .nds file:",
     "No se encontró un selector de archivos (zenity o kdialog). Escribe la ruta de tu archivo .nds de Radiant "
     "Historia (USA):"},
    {"Select your Radiant Historia (USA) ROM", "Elige tu ROM de Radiant Historia (USA)"},
    {"Nintendo DS ROM", "ROM de Nintendo DS"},
    {"All files", "Todos los archivos"},
    /* the ROM's check */
    {"No ROM selected.", "No hay ninguna ROM elegida."},
    {"Cannot open the file.", "No se puede abrir el archivo."},
    {"The file could not be read to its end.", "No se pudo leer el archivo completo."},
    {"Not Radiant Historia (USA): its game code is not BRJE.",
     "No es Radiant Historia (USA): su código de juego no es BRJE."},
    {"Radiant Historia (USA) by its header, but not the expected dump (SHA-1 %s). It may not run correctly.",
     "Es Radiant Historia (USA) según su cabecera, pero no la copia esperada (SHA-1 %s). Puede que no funcione "
     "bien."},
    {"%s, verified.", "%s, verificada."},
    {"The ROM chosen before cannot be used: %s", "La ROM elegida antes no se puede usar: %s"},
    {"Radiant Historia (USA), Spanish (Tales-Tra 1.1)", "Radiant Historia (USA), en español (Tales-Tra 1.1)"},
    {"Radiant Historia (USA), Spanish (Tales-Tra 1.1, antipiracy fix)",
     "Radiant Historia (USA), en español (Tales-Tra 1.1, con el fix antipiratería)"},
    /* the game's program made from the ROM */
    {"Preparing game", "Preparando el juego"},
    {"The game's program is being translated from your ROM for this computer. This is done once, and takes a few "
     "seconds.",
     "El programa del juego se está traduciendo desde tu ROM para este equipo. Se hace una sola vez y tarda unos "
     "segundos."},
    {"Starting", "Iniciando"},
    {"Checking the ROM", "Comprobando la ROM"},
    {"Reading the game's code", "Leyendo el código del juego"},
    {"Translating the game's code", "Traduciendo el código del juego"},
    {"Reading the sound processor's code", "Leyendo el código del procesador de sonido"},
    {"Translating the sound processor's code", "Traduciendo el código del procesador de sonido"},
    {"Compiling the game's code", "Compilando el código del juego"},
    {"Compiling the game's code (%d of %d)", "Compilando el código del juego (%d de %d)"},
    {"Done", "Listo"},
    {"The game could not be prepared.", "No se pudo preparar el juego."},
    {"There is no folder to keep the game's translated code in.",
     "No hay una carpeta donde guardar el código traducido del juego."},
    {"The ROM cannot be read: %s", "No se puede leer la ROM: %s"},
    {"The game_build folder that comes with this program is missing (%s). Unzip the release again, with all of its "
     "files.",
     "Falta la carpeta game_build que viene con este programa (%s). Vuelve a descomprimir la descarga con todos sus "
     "archivos."},
    {"This copy has no compiler (%s). Unzip the release again, with all of its files, or name a C compiler in RH_CC.",
     "Esta copia no tiene compilador (%s). Vuelve a descomprimir la descarga con todos sus archivos, o indica un "
     "compilador de C en RH_CC."},
    {"The compiler stopped: %s", "El compilador se detuvo: %s"},
    {"The compiler could not be started: %s", "No se pudo iniciar el compilador: %s"},
    {"The linker stopped: %s", "El enlazador se detuvo: %s"},
    {"The compiler made no module.", "El compilador no creó ningún módulo."},
    {"The translation left no list of its files.", "La traducción no dejó una lista de sus archivos."},
    {"The translation stopped: %s", "La traducción se detuvo: %s"},
    {"The translation of this ROM is not the one this version was made with (%.12s).",
     "La traducción de esta ROM no es la que se usó para crear esta versión (%.12s)."},
    {"This ROM's program code is not that of Radiant Historia (USA), nor of a translation of it that this version "
     "covers (code SHA-1 %s): it cannot be translated.",
     "El código de esta ROM no es el de Radiant Historia (USA), ni el de una traducción que esta versión admita "
     "(SHA-1 del código: %s): no se puede traducir."},
    {"The module could not be put in place: %s", "No se pudo colocar el módulo en su sitio: %s"},
    {"The build could not be started.", "No se pudo iniciar la preparación."},
    {"The build stopped without saying why.", "La preparación se detuvo sin indicar el motivo."},
    {"Cancelled.", "Cancelado."},
    {"%s (the build's log: %s)", "%s (registro: %s)"},
    /* settings */
    {"General", "General"},
    {"Controls", "Controles"},
    {"Graphics", "Gráficos"},
    {"Sound", "Sonido"},
    {"Close", "Cerrar"},
    {"Button layout", "Botones"},
    {"The game's X/Y labels change on the next start.",
     "Las etiquetas X/Y del juego cambian la próxima vez que se inicie."},
    {"Background gamepad input", "Usar el mando en segundo plano"},
    {"Pause when in background", "Pausar en segundo plano"},
    {"Show FPS", "Mostrar FPS"},
    {"Shows the frame rate while playing.", "Muestra los fotogramas por segundo durante el juego."},
    {"Fast forward", "Avance rápido"},
    {"Hold", "Mantener"},
    {"Toggle", "Alternar"},
    {"Reset keyboard", "Restablecer teclado"},
    {"Reset gamepad", "Restablecer mando"},
    {"Key", "Tecla"},
    {"Key 2", "Tecla 2"},
    {"Pad", "Mando"},
    {"Pad 2", "Mando 2"},
    {"Hotkeys", "Atajos"},
    {"Press a key...", "Pulsa tecla..."},
    {"Press a button...", "Pulsa botón..."},
    {"Click, then press a key or button. Right-click or Delete clears.",
     "Haz clic y pulsa una tecla o un botón. Clic derecho o Supr lo borra."},
    {"Bottom (A)", "Abajo (A)"},
    {"Right (B)", "Derecha (B)"},
    {"Left (X)", "Izquierda (X)"},
    {"Top (Y)", "Arriba (Y)"},
    {"D-pad up", "Cruceta arriba"},
    {"D-pad down", "Cruceta abajo"},
    {"D-pad left", "Cruceta izq."},
    {"D-pad right", "Cruceta der."},
    {"Share/Capture", "Compartir"},
    {"Touchpad", "Panel táctil"},
    {"Up", "Arriba"},
    {"Down", "Abajo"},
    {"Left", "Izquierda"},
    {"Right", "Derecha"},
    {"Pause menu", "Menú de pausa"},
    {"Save state", "Guardar estado"},
    {"Load state", "Cargar estado"},
    {"Previous quick slot", "Ranura anterior"},
    {"Next quick slot", "Ranura siguiente"},
    {"Fullscreen", "Pantalla completa"},
    {"Screenshot", "Captura"},
    {"Next display mode", "Modo de pantalla"},
    {"Single screen: inset", "Única: recuadro"},
    {"Single screen: swap", "Única: alternar"},
    {"Next resolution", "Otra resolución"},
    {"Switch renderer", "Renderizador"},
    {"Screenshot (internal resolution)", "Captura interna"},
    {"Renderer", "Renderizador"},
    {"What draws the game's visuals.", "Lo que dibuja los gráficos del juego."},
    {"No graphics card renderer is available.", "No hay ningún renderizador por tarjeta gráfica disponible."},
    {"In use: %s", "En uso: %s"},
    {"In use: AMD %s", "En uso: AMD %s"},
    {"Display mode", "Modo de pantalla"},
    {"Side by side", "Lado a lado"},
    {"Stacked", "Apiladas"},
    {"Single screen", "Pantalla única"},
    {"Main screen", "Pantalla principal"},
    {"Top", "Superior"},
    {"Bottom", "Inferior"},
    {"Show other screen", "Mostrar la otra pantalla"},
    {"Aspect ratio", "Relación de aspecto"},
    {"TV mode only.", "Solo en el modo TV."},
    {"The shape of the picture.", "La forma de la imagen."},
    {"UI", "Interfaz"},
    {"Standard (4:3)", "Estándar (4:3)"},
    {"Expanded", "Ampliada"},
    {"Wide aspect ratios only.", "Solo con relaciones de aspecto anchas."},
    {"The HUD stays in the middle.", "La interfaz se queda en el centro."},
    {"The HUD at the screen's edges.", "La interfaz va a los bordes de la pantalla."},
    {"Resolution", "Resolución"},
    {"Software: TV mode only.", "Software: solo en el modo TV."},
    {"Auto: the game's internal resolution follows the size of the window.",
     "Auto: la resolución interna del juego sigue el tamaño de la ventana."},
    {"Original: the game's original 240p resolution.", "Original: la resolución original del juego, 240p."},
    {"The game's internal resolution.", "La resolución interna del juego."},
    {"Downsampling", "Submuestreo"},
    {"Off", "No"},
    {"Renders larger and scales down. Disabled when resolution is set to Auto.",
     "Dibuja a mayor tamaño y reduce. No se usa con la resolución en Auto."},
    {"Hardware renderer only.", "Solo con el renderizador por hardware."},
    {"Smooths 3D edges.", "Suaviza los bordes 3D."},
    {"Smooths the whole 3D picture.", "Suaviza toda la imagen 3D."},
    {"Quality", "Calidad"},
    {"Performance", "Rendimiento"},
    {"Renders the 3D smaller and scales it up.", "Dibuja el 3D a menor tamaño y lo amplía."},
    {"FSR version", "Versión de FSR"},
    {"Auto uses the newest FSR available.", "Auto usa el FSR más reciente disponible."},
    {"Frame rate", "Fotogramas por segundo"},
    {"Display", "Pantalla"},
    {"Sets the game's frame rate.", "Los fotogramas por segundo del juego."},
    {"Screen scaling", "Escalado de pantalla"},
    {"Integer", "Entero"},
    {"Point", "Nítido"},
    {"Bilinear", "Bilineal"},
    {"How the picture is scaled to the window.", "Cómo se ajusta la imagen a la ventana."},
    {"Bilinear filtering", "Filtrado bilineal"},
    {"3D textures only (recommended)", "Solo texturas 3D (recomendado)"},
    {"Everything", "Todo"},
    {"Smooths 3D textures.", "Suaviza las texturas 3D."},
    {"DS vertex rounding", "Redondeo de vértices de DS"},
    {"3D wobbles as on the DS.", "El 3D tiembla como en la DS."},
    {"Vsync", "Sincronización vertical"},
    {"Volume", "Volumen"},
    {"Music", "Música"},
    {"Sound effects", "Efectos de sonido"},
    /* pause */
    {"Paused", "Pausa"},
    {"Resume", "Continuar"},
    {"Save states", "Estados guardados"},
    {"Quit to launcher", "Volver al inicio"},
    {"Exit game", "Salir del juego"},
    /* save states */
    {"Slots", "Ranuras"},
    {"Autosaves", "Autoguardados"},
    {"Slot %d", "Ranura %d"},
    {"Autosave", "Autoguardado"},
    {"No picture", "Sin imagen"},
    {"Empty", "Vacía"},
    {"(quick slot)", "(ranura rápida)"},
    {"Quick slot", "Uso rápido"},
    {"F5 and F7 save and load this slot.", "F5 y F7 guardan y cargan esta ranura."},
    {"Save", "Guardar"},
    {"Load", "Cargar"},
    {"Delete", "Eliminar"},
    {"No", "No"},
    {"(none)", "(ninguna)"},
    {"%s saves the quick slot and %s loads it; %s and %s change it.",
     "%s guarda en la ranura rápida y %s la carga; %s y %s la cambian."},
    {"English", "inglesa"},
    {"Spanish", "española"},
    {"other", "distinta"},
    {"%s ROM only", "Solo con la ROM %s"},
    {"Made with the %s ROM. Start the game with that ROM to load it.",
     "Hecho con la ROM %s. Inicia el juego con esa ROM para cargarlo."},
    {"Confirm", "Confirmar"},
    {"Save over %s?", "¿Sobrescribir %s?"},
    {"Save over %s? It is the %s ROM's.", "¿Sobrescribir %s? Es de la ROM %s."},
    {"Delete %s? It cannot be brought back.", "¿Eliminar %s? No se podrá recuperar."},
    {"Autosave at the start of each battle and in each new area",
     "Autoguardar al empezar cada combate y en cada zona nueva"},
    {"Autosaves kept", "Autoguardados que se conservan"},
    {"Older autosaves are deleted past this many. Those of another ROM are not counted.",
     "Al superar este número se eliminan los más antiguos. Los de otra ROM no cuentan."},
    {"No autosaves yet.", "Todavía no hay autoguardados."},
    {"Battle: %s", "Combate: %s"},
    {"Entered: %s", "Entrada: %s"},
    {"Battle", "Combate"},
    {"New area", "Zona nueva"},
    /* notices */
    {"Screenshot saved\n%s", "Captura guardada\n%s"},
    {"%s: saved when the game goes on", "%s: se guardará al continuar el juego"},
    {"Saved %s", "Guardado: %s"},
    {"Loaded %s", "Cargado: %s"},
    {"Deleted %s", "Eliminado: %s"},
    {"%s is empty", "%s: no hay nada guardado"},
    {"%s: not saved (%s)", "%s: no se guardó (%s)"},
    {"%s: not loaded (%s)", "%s: no se cargó (%s)"},
    {"%s is the %s ROM's: not loaded", "%s es de la ROM %s: no se cargó"},
    {"Slot %d is the %s ROM's: not saved over. Choose another quick slot.",
     "La ranura %d es de la ROM %s: no se sobrescribió. Elige otra ranura rápida."},
    {"Quick slot %d  (%s, %s ROM only)", "Ranura rápida %d  (%s, solo con la ROM %s)"},
    {"Quick slot %d  (%s)", "Ranura rápida %d  (%s)"},
    {"Quick slot %d  (empty)", "Ranura rápida %d  (vacía)"},
    {"error", "error"},
};

/* Keys, by SDL's names for them */
static const Line kKeys[] = {
    {"Return", "Intro"},
    {"Escape", "Esc"},
    {"Backspace", "Retroceso"},
    {"Space", "Espacio"},
    {"CapsLock", "Bloq Mayús"},
    {"PrintScreen", "Impr Pant"},
    {"ScrollLock", "Bloq Despl"},
    {"Pause", "Pausa"},
    {"Insert", "Insertar"},
    {"Home", "Inicio"},
    {"PageUp", "Re Pág"},
    {"Delete", "Supr"},
    {"End", "Fin"},
    {"PageDown", "Av Pág"},
    {"Right", "Derecha"},
    {"Left", "Izquierda"},
    {"Down", "Abajo"},
    {"Up", "Arriba"},
    {"Numlock", "Bloq Num"},
    {"Left Ctrl", "Ctrl izq."},
    {"Left Shift", "Mayús izq."},
    {"Left Alt", "Alt izq."},
    {"Right Ctrl", "Ctrl der."},
    {"Right Shift", "Mayús der."},
    {"Right Alt", "Alt Gr"},
};

/* How the runtime's save state errors begin */
static const Line kReasons[] = {
    {"cannot write ", "no se puede escribir "},
    {"cannot open ", "no se puede abrir "},
    {"cannot read ", "no se puede leer "},
    {"not at a safe point: ", "no es un punto seguro: "},
    {"not an rh_pc save state", "no es un estado guardado de rh_pc"},
    {"it is of another ROM", "es de otra ROM"},
    {"snapshot was written by another version of rh_pc", "se guardó con otra versión de rh_pc"},
    {"snapshot ends early", "el archivo está incompleto"},
    {"out of memory", "no hay memoria suficiente"},
};

/* The first of the system's languages, Spanish of any country or not */
static int SystemLanguage(void)
{
    static int lang;
    if (lang == 0) {
        SDL_Locale *l = SDL_GetPreferredLocales();
        lang = l != NULL && l[0].language != NULL && strcmp(l[0].language, "es") == 0 ? PORT_LANGUAGE_SPANISH
                                                                                        : PORT_LANGUAGE_ENGLISH;
        SDL_free(l);
    }
    return lang;
}

int Frontend_Language(void)
{
    int lang = Port_GetConfig()->language;
    return lang == PORT_LANGUAGE_AUTO ? SystemLanguage() : lang;
}

static const char *Find(const Line *lines, size_t n, const char *en)
{
    size_t i;
    if (Frontend_Language() != PORT_LANGUAGE_SPANISH) return en;
    for (i = 0; i < n; i++)
        if (strcmp(lines[i].en, en) == 0) return lines[i].es;
    return en;
}

const char *Frontend_Text(const char *en) { return Find(kLines, sizeof(kLines) / sizeof(kLines[0]), en); }
const char *Frontend_Reason(const char *err)
{
    static char text[400];
    size_t i;
    if (Frontend_Language() != PORT_LANGUAGE_SPANISH) return err;
    for (i = 0; i < sizeof(kReasons) / sizeof(kReasons[0]); i++) {
        size_t n = strlen(kReasons[i].en);
        if (strncmp(kReasons[i].en, err, n) != 0) continue;
        snprintf(text, sizeof(text), "%s%s", kReasons[i].es, err + n);
        return text;
    }
    return err;
}

const char *Frontend_KeyText(const char *name) { return Find(kKeys, sizeof(kKeys) / sizeof(kKeys[0]), name); }
