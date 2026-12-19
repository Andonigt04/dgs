// ─────────────────────────────────────────────────────────────────────────────────────────────────
// law_test — the rules of the social plane a player can touch, with no sockets: friends and guilds
// (social_graph.h) and the Law's contracts (law.h). Every rule comes with the case that refutes it:
// "refused" alone is indistinguishable from "broken", so each refusal has a twin that goes through.
// ─────────────────────────────────────────────────────────────────────────────────────────────────
#include "include/dgs/law.h"
#include "include/dgs/social_graph.h"

#include <cstdio>
#include <string>

static int g_pass = 0, g_fail = 0;
static void check(bool ok, const std::string& msg)
{
    if (ok) { ++g_pass; std::printf("  [ok]   %s\n", msg.c_str()); }
    else    { ++g_fail; std::printf("  [FAIL] %s\n", msg.c_str()); }
}

using namespace DGS;
namespace S = DGS::Social;
namespace L = DGS::Law;

static void applyAll(S::Graph& g, const S::Effects& fx)
{
    for (const auto& i : fx.guilds) g.apply(i);
    for (const auto& d : fx.deltas) g.apply(d);
}

static void testFriends()
{
    std::printf("── amigos\n");
    S::Graph g; S::Effects fx;
    check(!g.friendAsk(1, 1, fx).empty(), "nadie se pide amistad a si mismo");
    check(g.friendAsk(1, 2, fx).empty() && fx.notices.size() == 1 && fx.notices[0].to == 2 &&
          fx.notices[0].kind == S::NOTICE_FRIEND_ASKED, "1 pide a 2: a 2 le llega el aviso");
    check(fx.deltas.empty() && !g.areFriends(1, 2), "pedir NO es ser amigos");
    check(!g.friendAsk(1, 2, fx).empty(), "no se pide dos veces");
    check(!g.friendAccept(3, 1, fx).empty(), "3 no acepta lo que no le pidieron");
    fx = {};
    check(g.friendAccept(2, 1, fx).empty() && fx.deltas.size() == 2, "2 acepta: dos lados escritos");
    applyAll(g, fx);
    check(g.areFriends(1, 2) && g.areFriends(2, 1) && g.asks.empty(), "amigos en los dos sentidos, peticion cerrada");
    check(!g.friendAsk(2, 1, fx).empty(), "ya amigos: no se vuelve a pedir");

    fx = {};
    check(g.friendAsk(3, 4, fx).empty(), "3 pide a 4");
    fx = {};
    check(g.friendAsk(4, 3, fx).empty() && fx.deltas.size() == 2, "4 pide a 3 de vuelta = aceptar");
    applyAll(g, fx);
    check(g.areFriends(3, 4), "y son amigos");

    fx = {};
    check(g.friendAsk(5, 6, fx).empty(), "5 pide a 6");
    fx = {};
    check(g.friendDecline(6, 5, fx).empty() && fx.notices.size() == 1 && fx.notices[0].to == 5,
          "6 rechaza: a 5 le llega");
    check(!g.areFriends(5, 6) && g.asks.empty(), "rechazado: ni amigos ni peticion pendiente");

    fx = {};
    check(g.friendRemove(1, 2, fx).empty() && fx.deltas.size() == 2, "1 quita a 2 (los dos lados)");
    applyAll(g, fx);
    check(!g.areFriends(1, 2) && !g.areFriends(2, 1), "ya no son amigos");
    check(!g.friendRemove(1, 2, fx).empty(), "no se quita lo que no hay");
}

static uint32_t makeGuild(S::Graph& g, uint32_t leader, const std::string& name)
{
    S::Effects fx; uint32_t id = 0;
    g.guildCreate(leader, name, fx, &id);
    applyAll(g, fx);
    return id;
}

static void testGuilds()
{
    std::printf("── gremios\n");
    S::Graph g; S::Effects fx;
    const uint32_t G = makeGuild(g, 10, "Latoneros");
    check(G != 0 && g.rankOf(G, 10) == S::RANK_LEADER && g.nameOf(G) == "Latoneros", "crear: el que crea lo lidera");
    check(!g.guildCreate(10, "Otro", fx).empty(), "un gremio por jugador");
    check(!g.guildCreate(11, "Latoneros", fx).empty(), "dos gremios no se llaman igual");

    fx = {};
    check(!g.guildInvite(11, G, 12, fx).empty(), "quien no es del gremio no invita");
    check(g.guildInvite(10, G, 11, fx).empty() && fx.notices.size() == 1 && fx.notices[0].to == 11, "el lider invita a 11");
    check(!g.guildAccept(12, G, fx).empty(), "12 no tiene invitacion");
    fx = {};
    check(g.guildAccept(11, G, fx).empty(), "11 acepta");
    applyAll(g, fx);
    check(g.rankOf(G, 11) == S::RANK_MEMBER && g.invites.empty(), "11 es miembro y la invitacion se cerro");
    fx = {};
    check(!g.guildInvite(11, G, 12, fx).empty(), "un miembro raso no invita");

    fx = {};
    check(g.guildRank(10, G, 11, S::RANK_OFFICER, fx).empty(), "el lider asciende a 11 a oficial");
    applyAll(g, fx);
    fx = {};
    check(g.guildInvite(11, G, 12, fx).empty(), "un oficial SI invita");
    fx = {};
    check(g.guildDecline(12, G, fx).empty() && fx.notices.size() == 2, "12 rechaza: lo oyen lider y oficial");

    fx = {};
    g.guildInvite(10, G, 13, fx); fx = {}; g.guildAccept(13, G, fx); applyAll(g, fx);
    fx = {};
    check(!g.guildKick(13, G, 11, fx).empty(), "un miembro no expulsa a un oficial");
    check(!g.guildKick(11, G, 10, fx).empty(), "un oficial no expulsa al lider");
    fx = {};
    check(g.guildKick(11, G, 13, fx).empty(), "un oficial expulsa a un miembro");
    applyAll(g, fx);
    check(g.rankOf(G, 13) == S::RANK_NONE, "13 fuera");

    fx = {};
    check(!g.guildLeave(10, G, fx).empty(), "el lider no se va dejando gente sin lider");
    fx = {};
    check(g.guildRank(10, G, 11, S::RANK_LEADER, fx).empty(), "el lider pasa el liderazgo a 11");
    applyAll(g, fx);
    check(g.rankOf(G, 11) == S::RANK_LEADER && g.rankOf(G, 10) == S::RANK_OFFICER, "11 lidera, 10 queda de oficial");
    fx = {};
    check(g.guildLeave(10, G, fx).empty(), "ahora 10 puede irse");
    applyAll(g, fx);
    fx = {};
    check(g.guildLeave(11, G, fx).empty(), "el ultimo en irse...");
    applyAll(g, fx);
    check(!g.guildExists(G) && g.nameOf(G).empty(), "...disuelve el gremio");
}

static void testLaw()
{
    std::printf("── Law: contratos\n");
    S::Graph g;
    const uint32_t G = makeGuild(g, 20, "Gremio A");
    { S::Effects fx; g.guildInvite(20, G, 21, fx); fx = {}; g.guildAccept(21, G, fx); applyAll(g, fx); }
    L::Book law([&](const L::Actor& a, const L::Party& p) {
        if (p.kind == L::PARTY_PLAYER) return !a.node && a.uuid == p.id;
        if (p.kind == L::PARTY_GUILD) { auto r = g.rankOf(p.id, a.uuid); return !a.node && r != S::RANK_NONE && r >= S::RANK_OFFICER; }
        return a.node;
    });
    const L::Actor leader{ 20, false }, member{ 21, false }, ana{ 30, false }, server{ 0, true };

    // Una ALIANZA entre el gremio y una jugadora: no agresión (las dos) y pago (solo ella).
    L::Contract c;
    c.title = "Alianza del puerto"; c.templateName = "alianza";
    c.parties = { { L::PARTY_GUILD, G }, { L::PARTY_PLAYER, 30 } };
    c.clauses = { { "no_aggression", "", "pierde la fianza", "", L::BINDS_ALL },
                  { "payment", "{\"item\":\"coin\",\"n\":10,\"every_s\":86400}", "deuda doble", "acceso al puerto", 1 } };
    c.durationS = 60;
    c.proposer = 0;

    uint64_t id = 0;
    check(!law.propose(c, member, 1000, &id).empty(), "un miembro raso no firma por su gremio");
    check(!law.propose(c, ana, 1000, &id).empty(), "ni nadie de fuera por el gremio");
    check(law.propose(c, leader, 1000, &id).empty() && id != 0, "el lider propone (= firma su parte)");
    const L::Contract* k = law.contract(id);
    check(k && k->state == L::PROPOSED && k->signedBy[0] == 1 && k->signedBy[1] == 0, "propuesto: firmada solo la parte del gremio");
    check(!law.record(id, leader, 0, L::REC_BREACH, 1, 0, 1100, "x").empty(), "nada se registra en un contrato que aun no obliga");
    check(!law.sign(id, leader, 1, 1200).empty(), "el lider no firma por ella");
    check(law.sign(id, ana, 1, 1200).empty(), "ella firma");
    k = law.contract(id);
    check(k->state == L::ACTIVE && k->activeMs == 1200 && k->endsMs == 1200 + 60000, "todas las firmas: en vigor, el reloj empieza");

    check(!law.record(id, ana, 1, L::REC_BREACH, 0, 1, 2000, "").empty(), "la clausula de pago no obliga al gremio");
    check(law.record(id, leader, 0, L::REC_BREACH, 1, 1, 2000, "no pago el dia 3").empty(), "el gremio registra que ella no pago");
    k = law.contract(id);
    const L::Record& br = k->records.back();
    check(br.kind == L::REC_BREACH && br.party == 1 && br.clause == 1 && br.actor == 20 &&
          k->clauses[br.clause].penalty == "deuda doble", "el registro dice quien, que clausula, y su penalizacion");
    check(k->state == L::ACTIVE, "registrar NO rompe el contrato: la Law registra, no castiga");
    check(law.record(id, ana, 1, L::REC_FULFILLED, 1, 1, 2500, "pagado").empty(), "y tambien se registra el cumplimiento");

    check(law.rescind(id, ana, 1, 3000).empty() && law.contract(id)->state == L::ACTIVE, "rescindir una parte sola no basta");
    check(law.rescind(id, leader, 0, 3100).empty() && law.contract(id)->state == L::ENDED, "con todas: termina sin culpa");
    check(law.contract(id)->records.back().kind == L::REC_ENDED, "y queda escrito como rescindido");

    // Expira solo, y se abandona (unilateral) con registro.
    uint64_t id2 = 0;
    c.durationS = 5;
    law.propose(c, leader, 10000, &id2); law.sign(id2, ana, 1, 10000);
    check(law.tick(14999).empty(), "antes de su hora no expira");
    const auto ex = law.tick(15000);
    check(ex.size() == 1 && ex[0] == id2 && law.contract(id2)->state == L::ENDED &&
          law.contract(id2)->records.back().kind == L::REC_EXPIRED, "a su hora expira y lo registra");
    uint64_t id3 = 0;
    c.durationS = 0;
    law.propose(c, leader, 20000, &id3); law.sign(id3, ana, 1, 20000);
    check(law.tick(1ull << 50).empty(), "sin duracion no expira nunca");
    check(law.leave(id3, ana, 1, 21000, "me voy").empty() && law.contract(id3)->state == L::ENDED &&
          law.contract(id3)->records.back().kind == L::REC_LEFT, "abandonar se puede, y queda como ABANDONO");

    // Rechazar cancela; retirarla el que propone queda como retirada.
    uint64_t id4 = 0, id5 = 0;
    law.propose(c, leader, 30000, &id4);
    check(law.reject(id4, ana, 1, 30100, "no").empty() && law.contract(id4)->state == L::CANCELLED &&
          law.contract(id4)->records.back().kind == L::REC_REJECTED, "ella rechaza: cancelado");
    law.propose(c, leader, 30200, &id5);
    check(law.reject(id5, leader, 0, 30300).empty() && law.contract(id5)->records.back().kind == L::REC_WITHDRAWN,
          "el que propuso la retira: queda como retirada");

    // Facciones: solo el servidor.
    L::Contract f = c;
    f.title = "Paso por Karsk"; f.parties = { { L::PARTY_FACTION, 1 }, { L::PARTY_PLAYER, 30 } };
    f.clauses = { { "access", "{\"zone\":\"karsk\"}", "", "", L::BINDS_ALL } };
    f.proposer = 1;
    uint64_t id6 = 0;
    check(law.propose(f, ana, 40000, &id6).empty(), "ella propone a un imperio");
    check(!law.sign(id6, ana, 0, 40100).empty(), "un jugador no firma por un imperio");
    check(law.sign(id6, server, 0, 40100).empty() && law.contract(id6)->state == L::ACTIVE, "el servidor si (por el imperio)");

    // Limites y forma.
    L::Contract bad = c;
    bad.parties = { { L::PARTY_PLAYER, 30 } };
    check(!law.propose(bad, ana, 1, nullptr).empty(), "un contrato es entre al menos dos");
    bad = c; bad.parties = { { L::PARTY_GUILD, G }, { L::PARTY_GUILD, G } };
    check(!law.propose(bad, leader, 1, nullptr).empty(), "una parte no aparece dos veces");
    bad = c; bad.clauses.clear();
    check(!law.propose(bad, leader, 1, nullptr).empty(), "sin clausulas no hay contrato");
    bad = c; bad.clauses[0].binds = 5;
    check(!law.propose(bad, leader, 1, nullptr).empty(), "una clausula no obliga a una parte que no esta");

    // El registro se llena, pero nunca se reescribe: lo lleno se dice.
    uint64_t id7 = 0;
    law.propose(c, leader, 50000, &id7); law.sign(id7, ana, 1, 50000);
    int written = 0; std::string last;
    for (int i = 0; i < 400; ++i) { last = law.record(id7, leader, 0, L::REC_NOTE, 0, 0, 50001 + i, std::string(150, 'n')); if (!last.empty()) break; ++written; }
    check(written > 40 && !last.empty() && L::wireSize(*law.contract(id7)) <= L::MAX_CONTRACT_BYTES,
          "el registro se llena (" + std::to_string(written) + " notas) y lo dice, sin pasar de 16 KB");

    // Ida y vuelta por el cable.
    Packet p; L::packContract(p, *law.contract(id));
    L::Contract back;
    check(L::unpackContract(p, back) && back.id == id && back.records.size() == law.contract(id)->records.size() &&
          back.clauses[1].params == c.clauses[1].params && back.clauses[1].binds == 1 && back.state == L::ENDED,
          "un contrato vuelve del cable igual");
    Packet cut; cut.setBuffer(p.getRawData(), p.getSize() / 2);
    check(!L::unpackContract(cut, back), "medio contrato se rechaza (no se lee a medias)");

    // Plantillas.
    L::Template t; t.name = "Ayuda mutua del gremio"; t.owner = { L::PARTY_GUILD, G };
    t.clauses = { { "mutual_defense", "", "expulsion de la alianza", "", L::BINDS_ALL } };
    uint64_t tid = 0;
    check(!law.putTemplate(t, member, &tid).empty(), "un miembro raso no escribe plantillas del gremio");
    check(law.putTemplate(t, leader, &tid).empty() && law.findTemplate(tid), "el lider la escribe");
    t.id = tid; t.name = "Ayuda mutua (v2)";
    check(law.putTemplate(t, leader).empty() && law.findTemplate(tid)->name == "Ayuda mutua (v2)", "y la corrige");
    t.owner = { L::PARTY_PLAYER, 20 };
    check(!law.putTemplate(t, leader).empty(), "una plantilla no cambia de duenyo");
    check(!law.deleteTemplate(tid, ana).empty() && law.deleteTemplate(tid, leader).empty() && !law.findTemplate(tid),
          "solo su duenyo la borra");
}

int main()
{
    testFriends();
    testGuilds();
    testLaw();
    std::printf("\n== law_test: %d OK · %d FAILED ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
