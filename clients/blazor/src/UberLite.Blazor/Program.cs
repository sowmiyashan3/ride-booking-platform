using Microsoft.AspNetCore.Components.Web;
using Microsoft.AspNetCore.Components.WebAssembly.Hosting;
using UberLite.Blazor;
using UberLite.Blazor.Services;

var builder = WebAssemblyHostBuilder.CreateDefault(args);
builder.RootComponents.Add<App>("#app");
builder.RootComponents.Add<HeadOutlet>("head::after");

// server address: empty means same origin as the page, set ApiBase in appsettings.json otherwise (needs CORS)
var apiBase = builder.Configuration["ApiBase"];
var baseUri = string.IsNullOrWhiteSpace(apiBase)
    ? new Uri(new Uri(builder.HostEnvironment.BaseAddress), "/")
    : new Uri(apiBase.EndsWith('/') ? apiBase : apiBase + "/");

builder.Services.AddScoped(_ => new HttpClient { BaseAddress = baseUri });
builder.Services.AddScoped<BrowserStorage>();
builder.Services.AddScoped<AuthService>();
builder.Services.AddScoped<UberLiteApi>();

await builder.Build().RunAsync();
