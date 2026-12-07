"use client";

import { useEffect, useState } from "react";
import { GoogleAuthProvider, signInWithPopup, signOut } from "firebase/auth";
import { auth } from "@/lib/firebase";
import {
  ALLOWED_EMAILS,
  AQUARIUM_GOOD_PCT,
  AQUARIUM_LOW_PCT,
  COMMAND_TTL_MS,
  FOOD_GOOD_PCT,
  FOOD_LOW_PCT,
  GATEWAY_ID,
  METRIC_KEYS,
  NODE_ID,
  ONLINE_WINDOW_MS,
  type MetricKey,
} from "@/lib/config";
import {
  useAuthUser,
  useHistory,
  useLastChildren,
  useServerNow,
  useValue,
  type AiStatus,
  type Alert,
  type ControlState,
  type DeviceState,
  type FeedLogEntry,
  type Forecast,
  type GatewayLatest,
  type NodeLatest,
  type QueuedCommand,
  type Schedule,
  type WaterChange,
} from "@/lib/data";
import { evaluateMetric, staleEval, type MetricEval } from "@/lib/format";
import Header from "./Header";
import StatusCard, { type WatchItem } from "./StatusCard";
import WaterQuality from "./WaterQuality";
import TrendsChart from "./TrendsChart";
import TanksCard from "./TanksCard";
import DevicesCard from "./DevicesCard";
import ScheduleCard from "./ScheduleCard";
import AlertsCard from "./AlertsCard";
import { Button } from "./ui";

// Sign in with Google. Only the group's accounts (ALLOWED_EMAILS) get the dashboard;
// the database rules enforce the same list, so this screen is not the only lock.
// Nothing subscribes to the database until the account is allowed.
export default function Dashboard() {
  const user = useAuthUser();

  // An old anonymous session from the previous version: drop it and show the login.
  useEffect(() => {
    if (user?.isAnonymous) signOut(auth);
  }, [user]);

  if (user === undefined) return <Splash text="Connecting…" />;
  if (user === null || user.isAnonymous) return <LoginScreen />;

  const email = (user.email ?? "").toLowerCase();
  if (!user.emailVerified || !ALLOWED_EMAILS.includes(email)) {
    return <AccessDenied email={user.email ?? "this account"} />;
  }
  return <LiveDashboard email={email} />;
}

function LoginScreen() {
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState("");

  async function login() {
    setBusy(true);
    setError("");
    try {
      await signInWithPopup(auth, new GoogleAuthProvider());
    } catch (err) {
      const code = (err as { code?: string }).code ?? String(err);
      if (code !== "auth/popup-closed-by-user" && code !== "auth/cancelled-popup-request") setError(code);
    } finally {
      setBusy(false);
    }
  }

  return (
    <main className="grid min-h-screen place-items-center px-4">
      <div className="w-full max-w-sm rounded-2xl border border-slate-200/80 bg-white p-8 text-center shadow-sm">
        <h1 className="text-xl font-bold tracking-tight text-slate-900">
          Shar<span className="text-sky-700">K</span>Tan<span className="text-sky-700">K</span>
        </h1>
        <p className="mt-1 text-sm text-slate-500">Smart aquarium dashboard · group members only</p>
        <Button variant="primary" className="mt-6 w-full" onClick={login} disabled={busy}>
          {busy ? "Signing in…" : "Sign in with Google"}
        </Button>
        {error && (
          <p className="mt-3 text-sm text-rose-600">
            Could not sign in: {error}
            {error === "auth/operation-not-allowed" && (
              <span className="block text-slate-500">Turn on Google in Firebase Console → Authentication → Sign-in method.</span>
            )}
            {error === "auth/unauthorized-domain" && (
              <span className="block text-slate-500">Add this site to Firebase Console → Authentication → Settings → Authorized domains.</span>
            )}
          </p>
        )}
      </div>
    </main>
  );
}

function AccessDenied({ email }: { email: string }) {
  return (
    <main className="grid min-h-screen place-items-center px-4">
      <div className="w-full max-w-sm rounded-2xl border border-rose-200 bg-white p-8 text-center shadow-sm">
        <h1 className="text-xl font-bold text-rose-700">Access denied</h1>
        <p className="mt-2 text-sm text-slate-600">
          <b>{email}</b> is not allowed to use this dashboard. Sign in with a group member&apos;s Google account.
        </p>
        <Button className="mt-6 w-full" onClick={() => signOut(auth)}>
          Sign out
        </Button>
      </div>
    </main>
  );
}

function LiveDashboard({ email }: { email: string }) {
  const now = useServerNow();
  const node = useValue<NodeLatest>(`latest/${NODE_ID}`);
  const gateway = useValue<GatewayLatest>(`latest/${GATEWAY_ID}`).data;
  const history = useHistory(NODE_ID);
  const forecasts = useValue<Partial<Record<MetricKey, Forecast>>>("forecast").data ?? {};
  const ai = useValue<AiStatus>("ai/status").data;
  const devices = useValue<Record<string, DeviceState>>("devices").data;
  const control = useValue<ControlState>("control").data;
  const schedule = useValue<Schedule>("settings/schedule").data;
  const waterChange = useValue<WaterChange>("water_change").data;
  const feedLog = useLastChildren<FeedLogEntry>("feed_log", 20).data;
  const alerts = useLastChildren<Alert>("alerts", 20).data;
  const commands = useValue<Record<string, QueuedCommand>>("commands").data;

  if (node.error) {
    return (
      <Splash
        text={`Could not read the database: ${node.error}`}
        hint="Check the Realtime Database rules allow this account to read, and that the database URL in .env.local is correct."
      />
    );
  }

  const n = node.data;
  // latest/node1 stays in the database after the node dies, so old values must
  // not be judged as if they were live.
  const nodeAgeMs = n && typeof n.ts === "number" ? now - n.ts : null;
  const nodeStale = nodeAgeMs !== null && nodeAgeMs > ONLINE_WINDOW_MS;
  const evals = Object.fromEntries(
    METRIC_KEYS.map((k) => [k, nodeStale ? staleEval(nodeAgeMs) : evaluateMetric(k, n?.[k], history.points, now)]),
  ) as Record<MetricKey, MetricEval>;

  // Commands the gateway has not run yet. Older than COMMAND_TTL_MS = dropped by the gateway.
  const queued = (cmd: QueuedCommand["cmd"]) =>
    Object.values(commands ?? {}).some(
      (c) => c?.cmd === cmd && typeof c.ts === "number" && now - c.ts < COMMAND_TTL_MS,
    );
  const gatewayOnline = typeof gateway?.ts === "number" && now - gateway.ts < ONLINE_WINDOW_MS;

  const extra: WatchItem[] = [];
  // Same colours as the Tanks card: red below *_LOW_PCT, orange below *_GOOD_PCT
  const aq = gateway?.water_level_pct;
  if (aq !== undefined && aq < AQUARIUM_GOOD_PCT)
    extra.push({ level: aq < AQUARIUM_LOW_PCT ? "bad" : "watch", text: "the aquarium water level is low" });
  const food = gateway?.food_level_pct;
  if (food !== undefined && food < FOOD_GOOD_PCT)
    extra.push({ level: food < FOOD_LOW_PCT ? "bad" : "watch", text: "the food container is low" });

  const estopOn = !!control?.estop?.on;

  return (
    <main className="mx-auto w-full max-w-7xl space-y-5 px-4 py-6 sm:px-6 lg:py-8">
      <Header now={now} nodeTs={n?.ts} gatewayTs={gateway?.ts} estopOn={estopOn} email={email} />

      {estopOn && (
        <div className="rounded-xl border border-rose-200 bg-rose-50 px-4 py-3 text-sm text-rose-800">
          <b>Emergency stop is on.</b> All pumps and the feeder are stopped
          {control?.estop?.by ? ` (by ${control.estop.by})` : ""}. Press Resume when it is safe.
        </div>
      )}

      <StatusCard
        evals={evals}
        extraItems={extra}
        ai={ai}
        tdsForecast={forecasts.tds ?? null}
        waterChange={waterChange}
        estopOn={estopOn}
        nodeStaleMs={nodeStale ? nodeAgeMs : null}
        feedQueued={queued("feed")}
        waterChangeQueued={queued("water_change")}
        gatewayOnline={gatewayOnline}
        defaultPortions={Math.min(5, Math.max(1, Math.round(schedule?.portions ?? 1)))}
        now={now}
      />

      <WaterQuality node={n} gateway={gateway} evals={evals} live={!!n && !nodeStale} />

      <div className="grid gap-5 lg:grid-cols-[2fr_1fr]">
        <TrendsChart history={history.points} source={history.source} forecasts={forecasts} now={now} />
        <TanksCard gateway={gateway} />
      </div>

      <div className="grid gap-5 md:grid-cols-2 xl:grid-cols-3">
        <DevicesCard devices={devices} control={control} estopOn={estopOn} now={now} />
        <ScheduleCard schedule={schedule} feedLog={feedLog} waterChange={waterChange} tdsForecast={forecasts.tds ?? null} now={now} />
        <AlertsCard alerts={alerts} now={now} />
      </div>

      <footer className="pt-2 text-center text-xs text-slate-400">
        {n ? `Node ${n.node} · reading #${n.seq}` : "No reading from the sensor node yet"}
        {n?.rx !== undefined && n.lost !== undefined && n.rx + n.lost > 0
          ? ` · packet delivery ${((100 * n.rx) / (n.rx + n.lost)).toFixed(1)}%`
          : ""}
        {gateway?.rssi !== undefined ? ` · gateway Wi-Fi ${gateway.rssi} dBm` : ""}
      </footer>
    </main>
  );
}

function Splash({ text, hint }: { text: string; hint?: string }) {
  return (
    <main className="grid min-h-screen place-items-center px-4 text-center">
      <div>
        <p className="text-slate-600">{text}</p>
        {hint && <p className="mt-2 max-w-md text-sm text-slate-400">{hint}</p>}
      </div>
    </main>
  );
}
