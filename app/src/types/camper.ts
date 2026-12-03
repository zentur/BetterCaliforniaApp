export interface BoardStatus {
  model: string;
  batt_mv: number;
  batt_pct: number | null;
  modem_ready: boolean;
  modem_model: string;
  sim_ready: boolean;
  sim_state?: string;
  rssi_csq: number;
  rssi_dbm?: number | null;
  gnss_on?: boolean;
}

export interface BleStatus {
  paired: boolean;
  peer_addr?: string;
  connected: boolean;
  pairing_active?: boolean;
  awaiting_passkey?: boolean;
  status?: string;
  rssi?: number;
  last_poll_age_s?: number | null;
  poll_interval_min: number;
}

export interface AirHeaterStatus {
  installed?: boolean;
  running: boolean;
  normal?: boolean;
  permanent?: boolean;
  level: number;            // 1..10 (10 = HI)
  running_time_min: number; // 10..120 (10-min steps)
  remaining_min?: number;
  timer_armed?: boolean;
  error_code: number;
  error?: string;
}

export interface CamperStatus {
  uptime_s: number;
  transport: 'wifi' | 'lte-m' | 'demo';
  board: BoardStatus;
  ble: BleStatus;
  airheater: AirHeaterStatus;
  energy?: {
    batt2_v: number | null;
    batt2_current_a?: number | null;
    soc2_pct: number | null;
    solar_power_w?: number;
    shore_power_w?: number;
    shore_state?: string;
  };
  water?: {
    fresh_pct: number | null;
    fresh_l?: number | null;
    fresh_latched?: boolean;
    waste_pct: number | null;
  };
  cooler?: {
    installed?: boolean;
    on: boolean;
    level: number;
  };
  camping?: {
    master_on: boolean;
    usb_powered?: boolean;
  };
  vehicle?: {
    ignition_on: boolean | null;
  };
  env?: {
    temp_c: number | null;
    humidity_pct: number | null;
  };
}

export interface CommandResult {
  id: string;
  ok: boolean;
  applied: boolean;
  reason: string;
  uptime_s?: number;
}

export interface BrokerConfig {
  url: string;      // e.g. wss://tailscale-mqtt.<tailnet>.ts.net
  username: string;
  password: string;
  vanId: string;
  demoMode: boolean;
}

export type ConnectionState = 'disconnected' | 'connecting' | 'connected' | 'error';
