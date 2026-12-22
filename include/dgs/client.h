#ifndef DGS_CLIENT_H
#define DGS_CLIENT_H

#include "include/dgs/types.h"
#include "include/dgs/network.h"
#include "include/dgs/packet.h"
#include "include/dgs/world_clock.h"
#include "include/dgs/perception.h"
#include "include/dgs/ticket.h"
#include "include/dgs/social_graph.h"

#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <chrono>

namespace DGS
{
    class Client
    {
    public:
        ~Client() { disconnect(); }

        bool connect(const std::string& headHost, int headPort, const std::string& username, const std::string& password, const std::string& apiHost,  int apiPort);

        /// What the GAME wants its cluster to keep about this player. Opaque bytes: dgs stores them by uuid and
        /// never looks inside. Before `connect`. @return false if over MAX_PLAYER_PROFILE (nothing is kept).
        bool setProfile(const std::string& bytes)
        {
            if (bytes.size() > MAX_PLAYER_PROFILE) return false;
            m_profile = bytes;
            return true;
        }

        void disconnect();

        /// LO QUE ESTE JUGADOR DICE DE SI MISMO, en una sola llamada.
        ///
        /// ⚠️ ERAN TRES —`sendTransform`, `sendStats`, `sendInventory`— y las tres mandaban el MISMO
        /// paquete con un campo distinto relleno. No eran tres canales: eran tres formas de decir
        /// "esta es mi entidad", y tenerlas separadas costo dos bugs reales, los dos por la misma
        /// razon —que cada una tenia que acordarse de lo que las otras habian dicho—:
        ///
        ///   · `sendStats` mandaba una posicion a cero, o sea que declarar la vida te teletransportaba
        ///     al origen de tu chunk y S1 lo rechazaba como un salto;
        ///   · y un `sendTransform` posterior mandaba unos `Stats` en blanco que borraban la velocidad
        ///     declarada, dejando al jugador con el metro de holgura por todo margen.
        ///
        /// Ahora es una. Y lo que NO lleva es tan importante como lo que lleva: ni `type` ni `stats`,
        /// porque un cliente no decide que es ni a que velocidad se le juzga — eso lo pone la zona
        /// (ver `client_claims_e2e`). Lo que el juego tenga de suyo —vida, dano, inventario, lo que
        /// sea, que cambia de un juego a otro y no tiene por que parecerse a `Stats`— va en `data`,
        /// que es opaco y que el DGS no interpreta.
        ///
        /// `size = 0` significa "no tengo nada nuevo que decir de mi payload", no "mi payload esta
        /// vacio": es lo que permite que un inventario sobreviva a veinte transformadas por segundo
        /// sin viajar en cada una.
        ///
        /// Re-pregunta al head sola cuando cambias de chunk, y anuncia la frontera a la zona que dejas
        /// — sin eso el traspaso de autoridad no ocurre (ver la nota larga en el .cpp).
        void sendState(uint32_t uuid,
                       int32_t chunkX, int32_t chunkY, int32_t chunkZ,
                       const float pos[3], const float rot[4],
                       const uint8_t* data = nullptr, uint16_t size = 0);

        /// PIDE algo. No lo hace: lo pide.
        ///
        /// Un `sendTransform` es un hecho consumado — "estoy aqui" — y la zona lo comprueba y lo
        /// acepta. Una accion es una peticion: la zona la manda al validador con `kind = 1`, la ruta
        /// que falla CERRADO, y solo si vuelve aceptada ocurre algo. Por eso colocar una mesa es esto
        /// y no un `EntityTransfer` con `STATE_WORLD_OWNED`: lo segundo dejaba que un cliente creara
        /// objetos eternos por su cuenta, y la zona ya no se lo permite.
        ///
        /// El uuid del objeto NO se manda: lo asigna el servidor. Si lo eligiera quien pide, acertar
        /// un numero bastaria para sobrescribir la mesa de otro.
        ///
        /// Sin modulo de reglas cargado en el validador esto se RECHAZA siempre, y esa es la conducta
        /// correcta: una accion colada no se deshace.
        /// @return el numero con el que reconoceras la respuesta en `pollActionResults`, o 0 si ni
        ///         siquiera se pudo mandar (sin zona todavia).
        uint32_t sendAction(uint32_t actor, uint16_t action, uint32_t target,
                            int32_t chunkX, int32_t chunkY, int32_t chunkZ,
                            const float pos[3], uint16_t angle,
                            const uint8_t* data, uint16_t size);

        /// LOS VEREDICTOS QUE HAN LLEGADO desde la ultima vez que preguntaste.
        ///
        /// This is what makes optimistic prediction honest: a game places what you ask for at once, and must
        /// be able to UNDO it if the server says no.
        std::vector<ActionAck> pollActionResults();



        /// ⚠️ THE CHANNEL DECIDES WHICH WIRE IT TAKES, because it decides who is allowed to hear it.
        /// `CHAT_LOCAL` goes over the UDP link to the ZONE — the only process that knows who is near
        /// you, and which already computes exactly that every tick for the entity broadcast. Everything
        /// else goes to the social node, which is the only one that knows who is in your guild. The
        /// zone never learns what a guild is and the social node never learns where anybody stands.
        void sendChat(uint32_t uuid, const std::string& username, const std::string& text,
                      uint8_t channel = CHAT_GLOBAL);

        std::vector<EntityTransfer> pollEntities();
        std::vector<GhostDelta>     pollGhosts();
        std::vector<ChatMessage>    pollChats();

        /// THE SOCIAL PLANE A PLAYER CAN ASK OF (social_graph.h, law.h): befriend, guilds, contracts.
        /// Sends `r` with a fresh `reqId` and returns it (0 = no social link): the answer comes back as a
        /// PKT_SOCIAL_REPLY carrying that id.
        uint32_t sendSocialRequest(Social::Request r);
        /// Everything the social node sent that is not chat, in order: replies, notices (an ask, an
        /// invite), deltas (friends, guild roster), guild names, contracts and templates — whole
        /// packets, for the game to unpack with social_graph.h / law.h. Bounded like the world queue.
        std::vector<Packet>         pollSocial();

        /// PERCEPTION (perception.h). What the character only HEARS: anonymous points (cell centre +
        /// loudness), the latest whole set — no uuid, no type, by design. Empty = silence.
        std::vector<SoundPoint>     soundPoints();
        /// FIELD (zone_field.h): the datagrams of the world's state the zone sent since the last call, in order of
        /// arrival, for the game to apply. Opaque to the DGS. Bounded: if nobody takes them, the oldest go.
        std::vector<std::vector<uint8_t>> takeFieldState();
        /// Uuids the zone stopped sending because this character no longer perceives them: remove
        /// them NOW (waiting for them to expire leaves them frozen where they were last seen).
        std::vector<uint32_t>       pollGone();

        bool isConnected() const { return m_running.load(); }

        /// Is there a zone serving where this player is?
        ///
        /// ⚠️ CONNECTED IS NOT THE SAME AS PLAYABLE, and nothing said so. The head answers a chunk it
        /// cannot route with an all-zero ZoneResponse; `applyZone` now refuses it and keeps whatever
        /// zone it had, but `connect()` still returns true and the game happily draws a character in a
        /// world that receives none of its movement. Chat and social genuinely do work in that state,
        /// so refusing the connection would cost more than it buys — but a game has to be able to ASK,
        /// and until this existed it could not. False means: the login worked, the head is answering,
        /// and no zone covers where you are standing.
        bool hasZone() const { return m_zonePort != 0; }

        /// Is there a world clock, and what time is it in the world?
        ///
        /// Orbits, day/night, weather and tide are analytic functions of the world time, so every client
        /// must share it: the login (or world_node) hands out an anchor and this advances it with a steady
        /// clock. See docs/history/2026-09-07-world-clock-per-client.md
        ///
        /// `false` means nobody handed out an anchor, and the caller should keep its own clock rather
        /// than pretend: a wrong world time is worse than an unsynchronised one.
        /// El identificador que el login dio a ESTA sesion, o 0 si no dio ninguno.
        ///
        /// Sirve para que dos clientes no sean la misma entidad (ver `applyLoginKeys`). No es una
        /// identidad de cuenta: cambia en cada login.
        uint32_t sessionId() const { return m_session; }

        /// THE WORLD CLOCK comes from `world_node` (include/dgs/world_clock.h): synchronised
        /// continuously, corrected for the round trip, and told at once when the rate changes. The
        /// login's one-shot anchor above is only a STAND-IN until the first sample arrives — it is never
        /// corrected afterwards and cannot learn of a rate change, so it must not compete with the node.
        bool   hasWorldTime() const { return m_world.snapshot().valid() || m_haveWorldTime; }
        double worldTimeSeconds() const
        {
            {
                const WorldClock k = m_world.snapshot();
                if (k.valid()) return (double)k.nowWorldMs() / 1000.0;
            }
            if (!m_haveWorldTime) return 0.0;
            const double elapsed = std::chrono::duration<double>(
                std::chrono::steady_clock::now() - m_worldAnchor).count();
            return m_worldAtLogin + elapsed * m_worldScale;
        }
        /// Is the time coming from `world_node` (not the login stand-in)?
        bool worldClockSynced() const { return m_world.snapshot().valid(); }
        /// The world's description from `world_node` (seed, planet, weather time scale) — the INPUTS the
        /// engine's pure functions (terrain, WeatherSystem, tides) must be fed so that this client sees
        /// the same world as every zone. `version == 0` until the node has sent it.
        WorldInfo worldInfo() const { return m_world.info(); }
        double worldRate() const
        {
            const WorldClock k = m_world.snapshot();
            return k.valid() ? k.rate() : m_worldScale;
        }

        /// Follows `world_node` at host:port on a thread of its own. `connect` calls it with
        /// WORLD_HOST (default: the head's host) / WORLD_PLAYER_PORT (24441, the world node's PLAYER port);
        /// callable on its own too.
        /// Never blocks: a world node that is down is retried with backoff, and the last segment keeps
        /// being extrapolated meanwhile.
        void startWorldClock(const std::string& host, int port);
        void stopWorldClock();

        /// Where that zone is, for a log line or an overlay. Empty when `hasZone()` is false.
        std::string zoneEndpoint() const
        {
            return m_zonePort ? (m_zoneAddr + ":" + std::to_string(m_zonePort)) : std::string();
        }

        /// LO QUE PASA POR EL CABLE, para un panel de depuracion. Bytes acumulados de TODOS los
        /// enlaces (head TCP, zona UDP, social TCP), en las dos direcciones, y la latencia al HEAD.
        ///
        /// La latencia sale de dos fuentes y ninguna toca el protocolo: (1) cada consulta de zona se
        /// cronometra (pregunta → respuesta, lo que el head tarda de verdad en contestar), y (2) al
        /// llamar a `stats()` se lee el RTT que el kernel mide sobre el enlace TCP (`TCP_INFO`; Linux).
        /// El kernel solo lo actualiza cuando fluye algo por ese enlace, asi que entre consultas de
        /// zona la cifra es la ultima medida, no la actual. -1 = sin muestra todavia. La zona (UDP) no
        /// se mide: haria falta un ping/pong en el protocolo.
        struct LinkStats
        {
            uint64_t txBytes = 0, rxBytes = 0;
            float    headRttMs = -1.0f;                                   ///< ultima muestra
            float    headRttMinMs = -1.0f, headRttAvgMs = -1.0f, headRttMaxMs = -1.0f;
            uint32_t headRttSamples = 0;
            /// LA ZONA (UDP): ping/pong por el enlace del juego (ver `pingZone`). -1 = sin muestra.
            float    zoneRttMs = -1.0f;
            float    zoneRttMinMs = -1.0f, zoneRttAvgMs = -1.0f, zoneRttMaxMs = -1.0f;
            uint32_t zoneRttSamples = 0, pingsSent = 0, pingsLost = 0;
        };
        LinkStats stats();
        /// Manda UN ping a la zona (sin efecto si no hay zona). Quien lo llama decide la cadencia;
        /// `stats()` lo hace sola cada segundo si nadie lo ha hecho. Un ping sin pong en 2 s cuenta
        /// como perdido.
        void pingZone();

    private:
        TCPSocket m_tcp;     // → HeadServer  (control: which zone covers my chunk)
        UDPSocket m_udp;     // → ZoneServer  (the game plane: transforms out, the world in)
        // CHAT HAS ITS OWN LINK (to the social node), so a zone answer never waits behind other people's
        // conversation on the head's stream. See docs/history/2026-09-07-chat-moved-off-head.md
        TCPSocket m_social;  // → SocialNode  (chat, and the rules that go with it)

        std::string m_zoneAddr;
        int         m_zonePort = 0;

        // The world clock anchor (see `hasWorldTime`). Steady, not wall: the world must not jump when
        // the machine corrects its own time.
        // Has the head ever answered a zone query? Not "is there a zone" — that is `hasZone()`. This
        // separates a dead head from a live one saying nobody covers that chunk; see `connect`.
        std::vector<ActionAck>                m_actionAcks;           // ver pollActionResults()
        uint32_t                              m_nextActionId  = 1;    // correlacion cliente<->respuesta
        uint32_t                              m_session       = 0;   // ver sessionId()
        std::string                           m_profile;             // see setProfile
        std::string                           m_ticket;              // login ticket for TCP player ports (ticket.h)
        bool                                  m_headAnswered  = false;

        bool                                  m_haveWorldTime = false;
        double                                m_worldAtLogin  = 0.0;   // world seconds at the anchor
        double                                m_worldScale    = 1.0;   // world seconds per real second
        std::chrono::steady_clock::time_point m_worldAnchor{};

        // Where the chat service is. A login response may say (`socialHost`/`socialPort`); otherwise
        // the environment does, which is what a node would use.
        std::string m_socialHost;
        std::string m_worldHost;   ///< from the login answer ("worldHost"); empty = the head's address
        int         m_socialPort = 0;
        bool        m_socialUp   = false;

        int32_t m_lastChunkX = INT32_MIN;
        int32_t m_lastChunkY = INT32_MIN;
        int32_t m_lastChunkZ = INT32_MIN;

        // ⚠️ THE BORDER IS ANNOUNCED TO THE ZONE BEING LEFT, and until this existed the authority
        // handoff was unreachable code. See the long note in `sendTransform`. Zero = not crossing.
        uint64_t m_announceUntilMs = 0;

        // ⚠️ AQUI VIVIA EL PARCHE DE TENER TRES LLAMADAS. Habia que recordar los ultimos `Stats` y la
        // ultima posicion porque `sendStats` y `sendInventory` construian un `EntityTransfer` propio y
        // se pisaban entre ellos: uno mandaba la posicion a cero (teletransporte al origen del chunk,
        // rechazado por S1) y el otro los `Stats` en blanco (velocidad 0, todo movimiento rechazado).
        // Con una sola llamada no hay dos versiones de la misma entidad que puedan discrepar, asi que
        // no hay nada que recordar.

        // Contadores del cable (ver `stats`). Atomicos: los hilos de recepcion y el que envia son distintos.
        std::atomic<uint64_t> m_txBytes{0}, m_rxBytes{0};
        std::mutex            m_statMtx;
        LinkStats             m_stats;
        float                 m_lastKernelRttMs = -1.0f;
        void recordZoneRtt(float ms);
        uint32_t m_pingSeq = 0;
        std::chrono::steady_clock::time_point m_lastPingAt{};
        struct PingOut { uint32_t seq; std::chrono::steady_clock::time_point at; };
        std::vector<PingOut> m_pingsInFlight;   // bajo m_statMtx
        void recordHeadRtt(float ms);

        std::thread       m_recvThread;
        // A SECOND THREAD, BECAUSE THE WORLD ARRIVES ON A DIFFERENT SOCKET: `recvLoop` reads the head's TCP
        // link; this reads the zone's UDP broadcast (the game plane).
        // See docs/history/2026-09-07-client-never-read-broadcast.md
        std::thread       m_udpThread;
        std::thread       m_socialThread;
        WorldClockFollower m_world;          // see startWorldClock
        std::mutex        m_mtx;
        std::atomic<bool> m_running{ false };

        std::vector<EntityTransfer> m_incomingEntities;
        std::vector<GhostDelta>     m_incomingGhosts;
        std::vector<ChatMessage>    m_incomingChats;
        std::vector<Packet>         m_incomingSocial;
        std::atomic<uint32_t>       m_socialReqId{0};
        std::vector<SoundPoint>     m_soundPoints;
        std::vector<std::vector<uint8_t>> m_fieldState;
        std::vector<uint32_t>       m_gone;

        // ONE READER PER SOCKET: `recvLoop` owns the descriptor and hands the zone response over through
        // this pair. Two readers would swallow answers and could split one message between them.
        // See docs/history/2026-09-03-client-two-readers-one-socket.md
        std::condition_variable m_zoneCv;
        bool                    m_zoneAnswered = false;
        ZoneResponse            m_zoneResp{};

        void applyLoginKeys(const std::string& body);
        bool queryZone(uint32_t uuid, int32_t chunkX, int32_t chunkY, int32_t chunkZ);
        bool applyZone(const ZoneResponse& z);
        void recvLoop();
        void udpLoop();
        void socialLoop();
        void sendEntityUDP(const EntityTransfer& e);
    };
}

#endif // DGS_CLIENT_H
