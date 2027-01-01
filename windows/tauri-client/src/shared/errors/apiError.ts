export function getErrorCode(error: unknown): string | null {
  if (error && typeof error === "object") {
    const code = Reflect.get(error, "code");
    if (typeof code === "string" && code.length > 0) {
      return code;
    }
  }

  return null;
}

export function getErrorImageState(error: unknown): string | null {
  if (error && typeof error === "object") {
    const imageState = Reflect.get(error, "imageState");
    if (typeof imageState === "string" && imageState.length > 0) {
      return imageState;
    }
  }

  return null;
}

export function getErrorDetail(error: unknown): string | null {
  if (error && typeof error === "object") {
    const detail = Reflect.get(error, "detail");
    if (typeof detail === "string" && detail.length > 0) {
      return detail;
    }
  }

  return null;
}

export function getErrorMessage(error: unknown, fallback = "未知错误"): string {
  if (typeof error === "string") {
    return error;
  }

  if (error && typeof error === "object") {
    const message = Reflect.get(error, "message");
    if (typeof message === "string" && message.length > 0) {
      return message;
    }

    const detail = Reflect.get(error, "detail");
    if (typeof detail === "string" && detail.length > 0) {
      return detail;
    }

    const code = Reflect.get(error, "code");
    if (typeof code === "string" && code.length > 0) {
      return code;
    }
  }

  return fallback;
}
