# Service de lobby / signalisation P2P (Cloudflare Workers + Durable Objects)

Service ultra-léger (offre gratuite Cloudflare Workers) qui :
- liste les parties **publiques** (sans jamais exposer aucune adresse IP),
- gère les parties **privées** par code à 6 caractères,
- échange les endpoints NAT (`local` + `public`) uniquement entre l'hôte et le joueur qui rejoint,
- fournit un **relais WebSocket binaire de secours** si le perçage NAT UDP échoue (NAT symétrique strict).

Aucune donnée personnelle n'est stockée, les parties inactives expirent après 90 s, et toutes les entrées sont validées avec limitation de débit par IP.

## Déploiement (3 commandes)

```bash
cd services/lobby-worker
npx wrangler login
npx wrangler deploy
```

Wrangler affiche l'URL publique du service (ex. `https://bf3-recomp-lobby.<votre-sous-domaine>.workers.dev`).
Renseignez cette URL dans le menu **Multijoueur en ligne → Serveur de lobby** sur iOS (ou via `BF3_ONLINE_LOBBY_URL` sur Linux).
