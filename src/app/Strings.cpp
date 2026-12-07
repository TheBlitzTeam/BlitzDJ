#include "Strings.hpp"

#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace blitzdj::app
{
    namespace
    {
        bool portuguese = false;

        constexpr const char* english[] = {
            "Your intelligent party DJ, powered by Spotify.",
            "Connect with Spotify",
            "Finish the login in your browser...",
            "Cancel",
            "Spotify login failed",
            "Player",
            "AutoDJ",
            "Search",
            "Speakers",
            "NOW PLAYING",
            "Playing on %s",
            "Nothing playing",
            "Start Spotify on any device",
            "Up next",
            "Off — click to set it up",
            "Queueing %s",
            "Enable AutoDJ",
            "BlitzDJ picks and queues new tracks before the current one ends, avoiding repeats and mixing artists.",
            "Genre, mood or artist",
            "Queue 5 picks now",
            "Suggestions",
            "Click refresh to preview what AutoDJ would play.",
            "Refresh",
            "Songs, artists or albums",
            "Search Spotify and play or queue any track.",
            "No results.",
            "Added to the queue.",
            "Done.",
            "%s added to favorites.",
            "Audio output",
            "Party mode",
            "Keeps AutoDJ running and reconnects your Bluetooth speaker if it drops, resuming the music.",
            "Speaker reconnected — music resumed.",
            "Bluetooth speakers",
            "No Bluetooth speakers found.",
            "Bluetooth control is available on Linux. Use the system settings to pick a speaker.",
            "Bluetooth settings",
            "Connected",
            "Paired",
            "Connect",
            "Disconnect",
            "Spotify Connect",
            "No Spotify devices found. Open Spotify on a phone, computer or speaker.",
            "Play here",
            "Active",
            "Open Spotify",
            "Log out",
            "Volume",
            "Scan",
            "Speaker reconnected.",
            "Nearby speakers",
            "Scanning...",
            "Click Scan to find speakers around you, sorted by distance.",
            "No speakers found nearby. Turn the speaker on and put it in pairing mode.",
            "Very close",
            "Near",
            "In range",
            "Far",
            "Pair",
            "Connect when nearby",
            "When you get close to a speaker you already paired, BlitzDJ connects to it automatically, picking the closest one.",
            "Connecting to %s...",
            "Automatic login unavailable",
            "Port 8888 is busy or reserved by the system. After authorizing in the browser, copy the full address from the address bar (it starts with http://127.0.0.1:8888/callback) and paste it below. It is fine if the page shows an error.",
            "Paste the browser address here",
            "Finish login",
            "Open browser again",
            "Copy login link",
            "Playing audio",
            "System output",
            "No Bluetooth speaker connected. Connect one in the system Bluetooth settings and it shows up here.",
            "Sound",
            "Play music from this computer",
            "Music source",
            "Spotify",
            "This computer",
            "Plays mp3, flac, wav and ogg files from a folder. No Spotify account or Bluetooth speaker needed.",
            "%d songs found",
            "No songs found in this folder.",
            "Music folder",
            "Scan folder",
            "Scanning...",
            "Crossfade: %d s",
            "Crossfade: off",
            "Playing from this computer",
            "Press play to start your music",
            "DJ announcements",
            "A male voice introduces the songs, like a radio DJ.",
            "The DJ voice is not included in this build.",
            "The voice (about 65 MB) downloads when you turn this on.",
            "Downloading the voice...",
            "Loading the voice...",
            "Male voice ready",
            "Every song",
            "Every 2 songs",
            "Every 3 songs",
            "Hear the voice",
            "Balanced volume",
            "Evens out loud and quiet songs and skips silence between tracks.",
            "Search your music and play or queue any song.",
            "AutoDJ pick: %s",
            "%s removed from favorites.",
            "Add artist to favorites",
            "Remove artist from favorites",
            "Equalizer",
            "Bass: %+d dB",
            "Mid: %+d dB",
            "Treble: %+d dB",
            "Reset equalizer",
            "Avoid explicit songs",
            "Space: play or pause\nLeft / Right: seek 10 s\nCtrl+Left / Ctrl+Right: previous or next song\nUp / Down: volume\nCtrl+F: search",
            "Settings",
            "Account",
            "Keyboard shortcuts"
        };

        constexpr const char* portugueseTexts[] = {
            "Seu DJ inteligente para festas, com Spotify.",
            "Conectar com Spotify",
            "Termine o login no navegador...",
            "Cancelar",
            "Falha no login do Spotify",
            "Player",
            "AutoDJ",
            "Buscar",
            "Aparelhos",
            "TOCANDO AGORA",
            "Tocando em %s",
            "Nada tocando",
            "Abra o Spotify em algum dispositivo",
            "A seguir",
            "Desligado — clique para configurar",
            "Tocando %s",
            "Ativar AutoDJ",
            "O BlitzDJ escolhe e enfileira músicas novas antes da atual acabar, evitando repetições e variando os artistas.",
            "Gênero, clima ou artista",
            "Enfileirar 5 agora",
            "Sugestões",
            "Clique em atualizar para ver o que o AutoDJ tocaria.",
            "Atualizar",
            "Músicas, artistas ou álbuns",
            "Busque no Spotify e toque ou enfileire qualquer música.",
            "Nenhum resultado.",
            "Adicionada à fila.",
            "Pronto.",
            "%s adicionado aos favoritos.",
            "Saída de áudio",
            "Modo festa",
            "Mantém o AutoDJ rodando e reconecta a caixa Bluetooth se ela cair, voltando a tocar.",
            "Caixa reconectada — música retomada.",
            "Caixas Bluetooth",
            "Nenhuma caixa Bluetooth encontrada.",
            "O controle de Bluetooth funciona no Linux. Use as configurações do sistema para escolher a caixa.",
            "Configurações de Bluetooth",
            "Conectada",
            "Pareada",
            "Conectar",
            "Desconectar",
            "Spotify Connect",
            "Nenhum dispositivo do Spotify encontrado. Abra o Spotify em um celular, computador ou caixa.",
            "Tocar aqui",
            "Ativo",
            "Abrir Spotify",
            "Sair da conta",
            "Volume",
            "Procurar",
            "Caixa reconectada.",
            "Caixas por perto",
            "Procurando...",
            "Clique em Procurar para achar caixas ao seu redor, ordenadas pela distância.",
            "Nenhuma caixa encontrada por perto. Ligue a caixa e coloque no modo de pareamento.",
            "Muito perto",
            "Perto",
            "No alcance",
            "Longe",
            "Parear",
            "Conectar ao chegar perto",
            "Quando você chegar perto de uma caixa já pareada, o BlitzDJ conecta sozinho, escolhendo a mais próxima.",
            "Conectando à %s...",
            "Login automático indisponível",
            "A porta 8888 está ocupada por outro programa ou reservada pelo sistema. Depois de autorizar no navegador, copie o endereço completo da barra de endereços (começa com http://127.0.0.1:8888/callback) e cole abaixo. Tudo bem se a página mostrar erro.",
            "Cole aqui o endereço do navegador",
            "Concluir login",
            "Abrir o navegador de novo",
            "Copiar link do login",
            "Tocando áudio",
            "Saída do sistema",
            "Nenhuma caixa Bluetooth conectada. Conecte uma nas configurações de Bluetooth do sistema e ela aparece aqui.",
            "Som",
            "Tocar músicas do computador",
            "Fonte de música",
            "Spotify",
            "Este computador",
            "Toca arquivos mp3, flac, wav e ogg de uma pasta. Não precisa de conta do Spotify nem de caixa Bluetooth.",
            "%d músicas encontradas",
            "Nenhuma música encontrada nesta pasta.",
            "Pasta de músicas",
            "Escanear pasta",
            "Escaneando...",
            "Transição: %d s",
            "Transição: desligada",
            "Tocando do computador",
            "Aperte play para começar",
            "Apresentações do DJ",
            "Uma voz masculina apresenta as músicas, como um DJ de rádio.",
            "A voz do DJ não está incluída nesta versão.",
            "A voz (cerca de 65 MB) é baixada quando você ativar.",
            "Baixando a voz...",
            "Carregando a voz...",
            "Voz masculina pronta",
            "Toda música",
            "A cada 2",
            "A cada 3",
            "Ouvir a voz",
            "Volume equilibrado",
            "Iguala músicas altas e baixas e pula o silêncio entre as faixas.",
            "Busque nas suas músicas e toque ou enfileire qualquer uma.",
            "Escolha do AutoDJ: %s",
            "%s removido dos favoritos.",
            "Favoritar artista",
            "Remover artista dos favoritos",
            "Equalizador",
            "Graves: %+d dB",
            "Médios: %+d dB",
            "Agudos: %+d dB",
            "Zerar equalizador",
            "Evitar músicas explícitas",
            "Espaço: tocar ou pausar\nEsquerda / Direita: pular 10 s\nCtrl+Esquerda / Ctrl+Direita: música anterior ou próxima\nCima / Baixo: volume\nCtrl+F: buscar",
            "Ajustes",
            "Conta",
            "Atalhos do teclado"
        };

        static_assert(sizeof(english) / sizeof(english[0]) == static_cast<int>(Text::Count));
        static_assert(sizeof(portugueseTexts) / sizeof(portugueseTexts[0]) == static_cast<int>(Text::Count));

        bool startsWithPortuguese(const char* value)
        {
            return value && std::strncmp(value, "pt", 2) == 0;
        }
    }

    void initializeLanguage()
    {
#ifdef _WIN32
        portuguese = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_PORTUGUESE;
#else
        portuguese = startsWithPortuguese(std::getenv("LC_ALL")) ||
            startsWithPortuguese(std::getenv("LC_MESSAGES")) ||
            startsWithPortuguese(std::getenv("LANG")) ||
            startsWithPortuguese(std::getenv("LANGUAGE"));
#endif
    }

    const char* tr(Text text)
    {
        const auto index = static_cast<int>(text);
        return portuguese ? portugueseTexts[index] : english[index];
    }
}
