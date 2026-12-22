package top.niunaijun.blackboxa;

import android.app.Activity;
import android.net.Uri;
import android.os.Bundle;
import android.text.InputType;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;

public class ProxyActivity extends Activity {
    private EditText clone, proxy;

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (16 * getResources().getDisplayMetrics().density);
        box.setPadding(pad, pad * 4, pad, pad);
        clone = field(box, "Clone number (User 0, User 1 ...)");
        clone.setInputType(InputType.TYPE_CLASS_NUMBER);
        proxy = field(box, "socks5://user:pass@host:port  or  http://...");
        Button save = new Button(this);
        save.setText("Save (empty proxy = remove)");
        save.setOnClickListener(v -> save());
        box.addView(save);
        setContentView(box);
    }

    private EditText field(LinearLayout box, String hint) {
        EditText e = new EditText(this);
        e.setHint(hint);
        e.setSingleLine(true);
        box.addView(e);
        return e;
    }

    private void save() {
        try {
            int id = Integer.parseInt(clone.getText().toString().trim());
            File dir = new File(getFilesDir(), "proxy");
            dir.mkdirs();
            File file = new File(dir, id + ".conf");
            String text = proxy.getText().toString().trim();
            if (text.isEmpty()) {
                file.delete();
                toast("Proxy removed. Force stop the clone.");
                return;
            }
            Uri u = Uri.parse(text);
            String type = u.getScheme();
            if (!("socks5".equals(type) || "http".equals(type)) || u.getHost() == null || u.getPort() < 1) {
                toast("Format: socks5://user:pass@host:port");
                return;
            }
            String[] auth = u.getUserInfo() == null ? new String[]{""} : u.getUserInfo().split(":", 2);
            String data = type + "\n" + u.getHost() + "\n" + u.getPort() + "\n" + auth[0] + "\n"
                    + (auth.length > 1 ? auth[1] : "") + "\n";
            try (FileOutputStream out = new FileOutputStream(file)) {
                out.write(data.getBytes(StandardCharsets.UTF_8));
            }
            toast("Saved. Force stop the clone, then open it.");
        } catch (NumberFormatException e) {
            toast("Enter a clone number");
        } catch (IOException e) {
            toast("Save failed: " + e.getMessage());
        }
    }

    private void toast(String s) {
        Toast.makeText(this, s, Toast.LENGTH_LONG).show();
    }
}
