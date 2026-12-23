export interface CameraInfo {
  configured: boolean;
  enabled?: boolean;
  name?: string;
  status: string;
  rejected?: boolean; // логин или пароль камере не подошёл
  key_changed?: boolean; // пароль и адреса зашифрованы другим ключом
  unplayable_codec?: string; // браузер такое видео не покажет
  ip_address?: string;
  onvif_port?: number;
  username?: string;
  manufacturer?: string;
  model?: string;
  profiles?: { is_substream: boolean; width?: number; height?: number }[];
}

export interface MotionEvent {
  id: number;
  started_at: string;
  ended_at?: string;
  score?: number;
  thumbnail?: string;
}

export interface Recording {
  id: number;
  started_at: string;
  ended_at?: string;
  file_size?: number;
}

// зона в долях кадра (0..1)
export interface Zone {
  x: number;
  y: number;
  w: number;
  h: number;
}
