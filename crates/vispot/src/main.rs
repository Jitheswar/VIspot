use std::env;
use std::process;
use vispot::{resolve_game_dir, verify_pe32plus_x64};

fn main() {
    let cwd = env::current_dir().unwrap_or_else(|e| {
        eprintln!("vispot: failed to read current directory: {e}");
        process::exit(1);
    });

    let game_dir = match resolve_game_dir(&cwd) {
        Ok(dir) => dir,
        Err(e) => {
            eprintln!("vispot: {e}");
            process::exit(1);
        }
    };

    let exe_path = game_dir.join("game_scarlett_master.exe");
    if let Err(e) = verify_pe32plus_x64(&exe_path) {
        eprintln!("vispot: verification failed: {e}");
        process::exit(1);
    }

    println!(
        "VIspot ready: game_dir={} exe={}",
        game_dir.display(),
        exe_path.display()
    );
}
